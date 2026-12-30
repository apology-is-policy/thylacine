// dev9p Dev vtable unit tests (P5-attach-dev).
//
// Composes loopback transport + p9_client + dev9p root Spoor; exercises
// the Dev vtable surface (walk / open / read / write / close) end-to-end
// and verifies the operations route through the 9P client to the
// loopback responder. The lower layers (codec / session / transport /
// client) each have their own test suites; these tests verify the proxy
// composition.

#include "test.h"
#include "test_ear.h"

#include <thylacine/9p_client.h>
#include <thylacine/9p_session.h>
#include <thylacine/9p_transport.h>
#include <thylacine/9p_transport_loopback.h>
#include <thylacine/9p_transport_mq.h>
#include <thylacine/pipe.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/thread.h>
#include <thylacine/9p_wire.h>
#include <thylacine/burrow.h>
#include <thylacine/dev.h>
#include <thylacine/dev9p.h>
#include <thylacine/poll.h>
#include <thylacine/spoor.h>
#include <thylacine/stalk.h>
#include <thylacine/syscall.h>
#include <thylacine/types.h>
#include <thylacine/perm.h>
#include <thylacine/proc.h>
#include <thylacine/caps.h>
#include <thylacine/handle.h>
#include <thylacine/loom.h>
#include <thylacine/memaccount.h>
#include <thylacine/path.h>
#include <thylacine/territory.h>
#include <thylacine/9p_attach.h>
#include <thylacine/errno.h>
#include <thylacine/exec.h>
#include <thylacine/fid_payer.h>
#include <thylacine/image.h>
#include <thylacine/larder.h>
#include <thylacine/vivarium.h>
#include <thylacine/vma.h>

#include "../../mm/phys.h"             // the user pool, full
#include "../../mm/slub.h"             // kmalloc (the wb heap scratch)
#include "../../arch/arm64/exception.h"
#include "../../arch/arm64/uart.h"

// File-scope fixtures: neither fits the 16 KiB test thread stack. The client
// (~43 KiB, its 32 KiB inline send buffer) is on the heap, at no cost to the
// kernel image.
static void *fx_client_slot;
static struct p9_client *fx_client(void) {
    return test_fixture(&fx_client_slot, sizeof(struct p9_client));
}

static struct p9_loopback g_loopback;
// Sized to the fixture's negotiated msize (8192): a 9P endpoint's recv/resp
// buffers must hold a full msize frame (the task-#44 big-file Rread is the
// first reply that actually needs it -- the "hello"-era 4096 was under-msize).
#define DEV9P_FRAME 8192u
static u8 *fx_recv_buf(void) {
    static void *slot;
    return test_fixture(&slot, DEV9P_FRAME);
}
static u8 *fx_loopback_resp(void) {
    static void *slot;
    return test_fixture(&slot, DEV9P_FRAME);
}
// The FIFO for a server whose answers wait unread: a death abandons an op with its
// reply unread and flushes it, and the single-slot loopback refuses that Tflush
// (no real transport does) and so latches the session dead.
static struct p9_mq_loopback *fx_mq(void) {
    static void *slot;
    return test_fixture(&slot, sizeof(struct p9_mq_loopback));
}
static bool g_on_mq;

// A-2a: capture the Tsetattr fields dev9p_wstat_native put on the wire so a
// test can assert the T_WSTAT_* -> P9_SETATTR_* mask + values reached it.
static u32 g_setattr_valid, g_setattr_mode, g_setattr_uid, g_setattr_gid;
static u64 g_setattr_size;
static u64 g_setattr_atime_sec, g_setattr_atime_nsec;
static u64 g_setattr_mtime_sec, g_setattr_mtime_nsec;
static u32 g_setattr_fail_ecode;     // != 0: every Tsetattr answers Rlerror(ecode)
static u32 le32_at(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static u64 le64_at(const u8 *p) {
    u64 v = 0;
    for (int i = 0; i < 8; i++) v |= (u64)p[i] << (8 * i);
    return v;
}
// #955: capture the Treaddir request's `offset` (the opaque resume cookie) so a
// test can assert dev9p_readdir forwards a high-bit (>INT64_MAX) cookie verbatim
// rather than sign-clamping it to 0.
static u64 g_readdir_req_offset;
// The name the responder's one dirent carries: "foo" unless a test names another.
static const u8  g_rd_foo[] = {'f','o','o'};
static const u8 *g_rd_name = g_rd_foo;
static u32       g_rd_name_len = sizeof(g_rd_foo);

// #37: capture the Tread/Twrite request offsets so the positioned-I/O tests
// can assert the CALLER's offset (SYS_PREAD/SYS_PWRITE) vs the Spoor cursor
// (SYS_READ/SYS_WRITE) is what actually reaches the wire.
static u64 g_tread_req_offset, g_twrite_req_offset;
static u64 g_tread_seen;        // Tread RPC counter (task-#44 wire-op assertions)
static u64 g_tread_file_size;   // != 0: the loopback serves a pattern file this big
static u32 g_tread_clamp_once;  // != 0: the NEXT big-file Tread short-returns
                                // at most this many bytes (a legal mid-file
                                // short Rread -- the R-5 SA-F1 shape), then
                                // clears. The D44-audit F1 injection knob.

// POUNCE: when set, the Twalkgetattr responder answers one component SHORT
// (a partial walk) -- the session layer must then leave newfid unbound and
// dev9p_walk_attrs must leave nc untouched.
static bool g_dev9p_wga_partial;
// #50: the ONE-SHOT variant -- answer the next N Twalkgetattrs one short,
// then behave. Drives SYS_OPEN_CREATE's open-leg NOENT exactly once, so the
// bounded loop's RETRY-open (after a lost create race) resolves for real.
static u32  g_dev9p_wga_partial_n;
// #50: Tlcreate arrival counter -- the open-first economy + retry-vs-recreate
// discrimination reads it.
static u32  g_tlcreate_seen;
// M7: answer the next N NAMED Twalks Rlerror(ENOENT), then behave. The plain
// Twalk otherwise reports every component present, so without it a create's
// existence probe could never find a name absent.
static u32  g_twalk_enoent_n;

// F1 write-behind: wire-op counters, sequencing, payload capture + fault
// injection for the wb_* tests. g_wire_seq bumps on EVERY request the
// responder sees; the per-op last_seq captures let a test assert ordering
// (the flush Twrite must precede the close Tclunk / the fsync Tfsync).
static u32  g_wire_seq;
static u32  g_twrite_seen;
static u32  g_twrite_last_seq, g_clunk_last_seq, g_tfsync_last_seq;
// LARDER-DESIGN 12.6 (M23): when a peer's own op reached the wire, and path
// overrides that make a walk and a Tlopen name the created file (Rlcreate's
// 0x77) instead of their canonical 0x10+i and 0x42.
static u32  g_tlopen_last_seq, g_tread_last_seq, g_wga_last_seq, g_tsetattr_last_seq;
static u64  g_twalk_path_ov, g_tlopen_path_ov;   // 0: the canonical paths
static u32  g_twrite_fail_ecode;     // != 0: the NEXT Twrite answers Rlerror(ecode), then clears
static u32  g_twrite_piece;          // != 0: a Twrite takes no more than this
static u32  g_twrite_fail_at;        // != 0: g_twrite_fail_ecode waits for this Twrite of the log
static u32  g_tlopen_fail_ecode; // one-shot Tlopen errno control
static u32  g_mkdir_fail_ecode;      // != 0: the NEXT Tmkdir answers Rlerror(ecode), then clears
static u32  g_tlcreate_fail_ecode;   // #99: != 0: the NEXT Tlcreate answers Rlerror(ecode), then clears
static u64  g_ga_valid = 0x7ffu;     // the Rgetattr valid mask (default BASIC)
static u32  g_create_gid;            // the gid the last Tlcreate / Tmkdir carried
static u32  g_create_mode;           // M8: the mode the last Tlcreate / Tmkdir carried
static u32  g_create_flags;          // the open flags the last Tlcreate carried
static u32  g_mkdir_seen;            // Tmkdirs on the wire
static u32  g_mkdir_fids;            // fids charged to the caller as the last Tmkdir went out
static u32  g_ga_mode = 0100644u;    // M8: the mode every attribute reply reports
static u32  g_ga_gid = 0x5678u;      // F-5: the gid every Rgetattr reports
static u32  g_ga_fail_ecode;         // != 0: every Tgetattr answers Rlerror(ecode)
static struct Proc *g_ga_kill_proc;  // marked dying as the next Tgetattr is answered
static u64  g_ga_gen;                // B-3h: the generation every Rgetattr reports
static bool g_ga_follows;            // the file is as long as the Twrites made it, and its mtime is their count
static u32  g_tgetattr_seen;         // B-3h: Tgetattrs since the last lock_wire_reset
static u64  g_tgetattr_mask;         // B-3h: the last Tgetattr's request mask
static u32  g_tgetattr_fid;          // the last Tgetattr's fid
static u64  g_ga_path = 0x33u;       // the qid.path every Rgetattr reports
static u32  g_twalk_newfid;          // the last named Twalk's newfid
static u8   g_twalk_type_ov;         // 0: every walked component is P9_QTFILE
static u32  g_create_ga_fail;        // F-5: m8_wire_mode's create alone runs under it
static u64  g_create_ga_valid = 0x7ffu;   // and under this valid mask
static u8  *g_twrite_cap_buf;        // payload capture of the LAST Twrite (heap, 8 KiB)
#define WB_CAP_BUF_SZ 8192u
static u32  g_twrite_cap_len;
static u64  g_twrite_cap_off;
static u64  g_twrite_off_log[8];     // offsets of the first 8 Twrites since reset
static u32  g_twrite_log_n;
static bool g_twrite_pat_on;         // verify every payload byte == wb_pat(off+i)
static bool g_twrite_pat_ok;
static u64  g_twrite_total;          // accumulated payload bytes since reset

static u8 wb_pat(u64 o) { return (u8)((o * 29u) ^ (o >> 7) ^ 0xA5u); }

// Shared heap scratch for the wb_* tests (32 KiB -- the largest single write
// they stage). Heap, not static: the kernel image's L3 window is finite and
// the UBSan build sits near it; tests run serially so sharing is safe.
static u8 *wb_scratch(void) {
    static u8 *s;
    if (!s) s = kmalloc(32768, 0);
    return s;
}

static void wb_wire_reset(void) {
    if (!g_twrite_cap_buf) g_twrite_cap_buf = kmalloc(WB_CAP_BUF_SZ, 0);
    g_wire_seq = 0;
    g_twrite_seen = 0;
    g_twrite_last_seq = g_clunk_last_seq = g_tfsync_last_seq = 0;
    g_tlopen_last_seq = g_tread_last_seq = g_wga_last_seq = g_tsetattr_last_seq = 0;
    g_twrite_fail_ecode = 0;
    g_twrite_cap_len = 0;
    g_twrite_cap_off = 0;
    g_twrite_log_n = 0;
    g_twrite_pat_on = false;
    g_twrite_pat_ok = true;
    g_twrite_total = 0;
    g_tread_seen = 0;
}

// FID-LIFECYCLE cached-open: wire-op counters (which ops actually hit the
// wire -- the fidless open's whole point is Tlopen/Tclunk NEVER do) + shape
// overrides on the Rwalkgetattr body so tests can drive the leaf's size /
// qid.version / qid.type (the canonical body is size 0x200+e / vers 0 / FILE).
static u32  g_wga_seen, g_lopen_seen, g_clunk_seen;
static u32  g_wga_newfid, g_tlopen_fid, g_tread_fid, g_setattr_fid;   // which fid each op named
static u32  g_tfsync_seen, g_tfsync_fid;   // Tfsyncs since a test zeroed it; the last one's fid
static u32  g_tfsync_fail_ecode;          // != 0: the NEXT Tfsync answers Rlerror(ecode), then clears
static u64  g_wga_mask;                 // the last Twalkgetattr's request mask
static u32  g_clunk_fids[4], g_clunk_fid_n;   // the first Tclunks' fids since a reset
static u32  g_wga_newfids[4], g_wga_newfid_n; // the first Twalkgetattrs' newfids since a test zeroed it
// Votes M24, M24a: on a Twrite, Tlopen or Tsetattr, the pins standing on
// g_m24_path as it reached the server; and an event naming g_m24_event_path,
// raised once while the next Twrite is on the wire.
static bool g_m24_probe;
static u64  g_m24_path;
static u8   g_m24_type[8];
static u32  g_m24_pins[8];
static u32  g_m24_log_n;
static u64  g_m24_event_path;
// Round 10 F4: an event naming this path, raised once while the next Tgetattr is on
// the wire (a change landing during a plain walk's ask).
static u64  g_ga_event_path;
static struct dev9p_priv *g_ga_lands;    // its run lands while the next Tgetattr is answered
static bool g_ga_forgets;                // and its anchor goes with it
static void run_lands(struct dev9p_priv *p, bool forgets);
// The qid.version an Rgetattr and an Rlopen report (0: the canonical 0).
static u32  g_ga_vers;
static u32  g_tlopen_vers;
static u64  g_wga_path_base = 0x20;  // Rwalkgetattr qid.path = base + component
static u32  g_unlinkat_fail_ecode;   // != 0: the NEXT Tunlinkat answers Rlerror, then clears
static u32  g_renameat_fail_ecode;   // #80: != 0: the NEXT Trenameat answers Rlerror, then clears
static bool g_wga_size_ov_on;
static u64  g_wga_size_ov;
static u32  g_wga_vers_ov;    // 0 = the canonical body (version 0)
static u8   g_wga_type_ov;    // 0 = the canonical P9_QTFILE
static u32  g_wga_lerror_ecode;  // != 0: the NEXT Twalkgetattr answers Rlerror, then clears
static bool g_wga_no_gen;        // an Rwalkgetattr leaves the generation out of `valid`
// A peer thread reaching a cached open's first need: its fid lands while this
// call's Twalkgetattr or Tlopen is on the wire. One-shot.
static struct dev9p_priv *g_race_kfid_priv;
static struct dev9p_priv *g_race_rfid_priv;
static u32 g_race_fid;

// B-3h file locks: what the last Tlock / Tgetlock / zero-name Twalk carried,
// and the answers the responder gives. lock_wire_reset() restores them all.
static u32  g_tlock_seen, g_tlock_last_seq, g_tgetlock_seen;
static u32  g_tlock_fid, g_tlock_flags, g_tlock_proc_id, g_tgetlock_proc_id;
static u8   g_tlock_client[16];
static u8   g_tlock_type;
static u64  g_tlock_start, g_tlock_len;
static u16  g_tlock_cid_len, g_tgetlock_cid_len;
static u8   g_tlock_status;            // the Rlock status (0 = SUCCESS)
static u32  g_tlock_fail_ecode;        // != 0: every Tlock answers Rlerror(ecode)
static u32  g_tgetlock_fid;
static u8   g_tgetlock_type;
static u64  g_tgetlock_start, g_tgetlock_len;
static u8   g_gl_type = 2;             // the Rgetlock answer (2 = UNLCK)
static u64  g_gl_start, g_gl_len;
static u32  g_tgetlock_fail_ecode;     // != 0: every Tgetlock answers Rlerror(ecode)
static u32  g_twalk_clone_seen, g_twalk_clone_fid, g_twalk_clone_newfid;
static u32  g_twalk_clone_fail_ecode;  // != 0: the NEXT zero-name Twalk answers Rlerror, then clears

static void lock_wire_reset(void) {
    g_tlock_seen = g_tlock_last_seq = g_tgetlock_seen = 0;
    g_tlock_fid = g_tlock_flags = g_tlock_proc_id = 0;
    g_tlock_type = 0xff;
    g_tlock_start = g_tlock_len = 0;
    g_tlock_cid_len = 0xffff;
    g_tgetlock_cid_len = 0xffff;
    g_tlock_status = P9_LOCK_SUCCESS;
    g_tlock_fail_ecode = 0;
    g_tgetlock_fid = g_tgetlock_proc_id = 0;
    g_tgetlock_type = 0xff;
    g_tgetlock_start = g_tgetlock_len = 0;
    g_gl_type = P9_LOCK_TYPE_UNLCK;
    g_gl_start = g_gl_len = 0;
    g_tgetlock_fail_ecode = 0;
    g_twalk_clone_seen = g_twalk_clone_fid = g_twalk_clone_newfid = 0;
    g_twalk_clone_fail_ecode = 0;
    g_ga_gen = 0;
    g_wga_no_gen = false;
    g_tgetattr_seen = 0;
    g_tgetattr_mask = 0;
    g_tgetattr_fid  = 0;
    g_ga_path       = 0x33u;
    g_twalk_newfid  = 0;
    g_twalk_type_ov = 0;
}

static int lock_rlerror(u8 *resp, size_t resp_cap, u16 tag, u32 ec) {
    if (resp_cap < P9_HDR_LEN + 4) return -1;
    resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
    resp[4] = P9_RLERROR;
    resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
    for (int i = 0; i < 4; i++) resp[7 + i] = (u8)(ec >> (8 * i));
    return 11;
}
static u32  g_walk_lerror_ecode; // != 0: the NEXT Twalk answers Rlerror, then clears

// What a test can have the server answer, back to the usual: an assert returns from its test, so one that
// fails leaves what it set. A new one of these belongs in here.
static void server_says_the_usual(void) {
    g_setattr_fail_ecode = 0;
    g_rd_name = g_rd_foo;
    g_rd_name_len = sizeof(g_rd_foo);
    g_tread_file_size = 0;
    g_tread_clamp_once = 0;
    g_dev9p_wga_partial = false;
    g_dev9p_wga_partial_n = 0;
    g_twalk_enoent_n = 0;
    g_twalk_path_ov = g_tlopen_path_ov = 0;
    g_twrite_fail_ecode = g_twrite_piece = g_twrite_fail_at = 0;
    g_twrite_pat_on = false;
    g_tlopen_fail_ecode = 0;
    g_mkdir_fail_ecode = 0;
    g_tlcreate_fail_ecode = 0;
    g_ga_valid = 0x7ffu;
    g_ga_mode = 0100644u;
    g_ga_fail_ecode = 0;
    g_ga_kill_proc = NULL;
    g_ga_event_path = 0;
    g_ga_lands = NULL;
    g_ga_forgets = false;
    g_ga_vers = 0;
    g_tfsync_fail_ecode = 0;
    g_m24_probe = false;
    g_m24_event_path = 0;
    g_tlopen_vers = 0;
    g_wga_path_base = 0x20;
    g_unlinkat_fail_ecode = 0;
    g_renameat_fail_ecode = 0;
    g_wga_size_ov_on = false;
    g_wga_size_ov = 0;
    g_wga_vers_ov = 0;
    g_wga_type_ov = 0;
    g_wga_lerror_ecode = 0;
    g_race_kfid_priv = g_race_rfid_priv = NULL;
    g_walk_lerror_ecode = 0;
    lock_wire_reset();
}

// Canonical responder — synthesizes valid Rmsgs for every op type
// dev9p might issue. Mirrors the responder used in test_9p_client.c
// but adds Rclunk handling for the close path.
static int dev9p_responder(void *ctx, const u8 *req, size_t req_len,
                            u8 *resp, size_t resp_cap) {
    (void)ctx;
    if (req_len < P9_HDR_LEN) return -1;
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) < 0) return -1;
    g_wire_seq++;   // F1 wb ordering witness (every request bumps)
    if (g_m24_probe && g_m24_log_n < 8 &&
        (type == P9_TWRITE || type == P9_TLOPEN || type == P9_TSETATTR)) {
        g_m24_type[g_m24_log_n] = type;
        g_m24_pins[g_m24_log_n] = dev9p_wb_pins(fx_client(), g_m24_path);
        g_m24_log_n++;
    }
    if (g_m24_event_path && type == P9_TWRITE) {
        u64 ep = g_m24_event_path;
        g_m24_event_path = 0;
        larder_attr_invalidate(&fx_client()->larder, ep);
    }

    if (type == P9_TVERSION) {
        size_t total = P9_HDR_LEN + 4 + 2 + 8;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = (u8)((total >> 8) & 0xff);
        resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RVERSION;
        resp[5] = 0xff; resp[6] = 0xff;
        resp[7] = 0; resp[8] = 0x20; resp[9] = 0; resp[10] = 0;     // msize=8192
        resp[11] = 8; resp[12] = 0;
        const char *v = "9P2000.L";
        for (int i = 0; i < 8; i++) resp[13 + i] = (u8)v[i];
        return (int)total;
    }
    if (type == P9_TATTACH) {
        size_t total = P9_HDR_LEN + P9_QID_LEN;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RATTACH;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = P9_QTDIR;
        for (int i = 0; i < 4; i++) resp[8 + i] = 0;
        resp[12] = 1; for (int i = 1; i < 8; i++) resp[12 + i] = 0;
        return (int)total;
    }
    if (type == P9_TWALK) {
        if (g_walk_lerror_ecode) {
            u32 ec = g_walk_lerror_ecode;
            g_walk_lerror_ecode = 0;
            size_t etotal = P9_HDR_LEN + 4;
            if (resp_cap < etotal) return -1;
            resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
            resp[4] = P9_RLERROR;
            resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
            resp[7] = (u8)(ec & 0xff);         resp[8] = (u8)((ec >> 8) & 0xff);
            resp[9] = (u8)((ec >> 16) & 0xff); resp[10] = (u8)((ec >> 24) & 0xff);
            return (int)etotal;
        }
        // Inspect Twalk body to learn nwname; respond with that many
        // qids so partial-walk checks pass. Body offset: hdr(7) +
        // fid(4) + newfid(4) = 15; nwname at 15..17.
        if (req_len < P9_HDR_LEN + 4 + 4 + 2) return -1;
        u16 nwname = (u16)req[15] | ((u16)req[16] << 8);
        if (nwname > 0) g_twalk_newfid = le32_at(req + 11);
        if (nwname == 0) {
            g_twalk_clone_seen++;
            g_twalk_clone_fid    = le32_at(req + 7);
            g_twalk_clone_newfid = le32_at(req + 11);
            if (g_twalk_clone_fail_ecode) {
                u32 ec = g_twalk_clone_fail_ecode;
                g_twalk_clone_fail_ecode = 0;
                return lock_rlerror(resp, resp_cap, tag, ec);
            }
        }
        if (g_twalk_enoent_n > 0 && nwname > 0) {
            g_twalk_enoent_n--;
            size_t etotal = P9_HDR_LEN + 4;
            if (resp_cap < etotal) return -1;
            resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
            resp[4] = P9_RLERROR;
            resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
            resp[7] = 2; resp[8] = 0; resp[9] = 0; resp[10] = 0;     // ENOENT
            return (int)etotal;
        }
        size_t body_len = 2 + (size_t)nwname * P9_QID_LEN;
        size_t total = P9_HDR_LEN + body_len;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = (u8)((total >> 8) & 0xff);
        resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RWALK;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)(nwname & 0xff); resp[8] = (u8)((nwname >> 8) & 0xff);
        for (u16 i = 0; i < nwname; i++) {
            size_t off = P9_HDR_LEN + 2 + (size_t)i * P9_QID_LEN;
            resp[off] = g_twalk_type_ov ? g_twalk_type_ov : P9_QTFILE;
            for (int j = 0; j < 4; j++) resp[off + 1 + j] = 0;
            u64 qp = g_twalk_path_ov ? g_twalk_path_ov : (u64)(0x10 + i);  // distinguishable
            for (int j = 0; j < 8; j++) resp[off + 5 + j] = (u8)(qp >> (8 * j));
        }
        return (int)total;
    }
    if (type == P9_TCLUNK) {
        g_clunk_seen++;
        g_clunk_last_seq = g_wire_seq;   // F1 wb ordering witness
        if (g_clunk_fid_n < 4 && req_len >= P9_HDR_LEN + 4)
            g_clunk_fids[g_clunk_fid_n++] = le32_at(req + 7);
        // Empty body.
        if (resp_cap < P9_HDR_LEN) return -1;
        resp[0] = 7; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RCLUNK;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        return (int)P9_HDR_LEN;
    }
    if (type == P9_TLOPEN) {
        g_lopen_seen++;
        g_tlopen_last_seq = g_wire_seq;
        if (req_len >= P9_HDR_LEN + 4) g_tlopen_fid = le32_at(req + 7);
        if (g_race_rfid_priv) {
            __atomic_store_n(&g_race_rfid_priv->co_rfid, g_race_fid, __ATOMIC_RELEASE);
            g_race_rfid_priv = NULL;
        }
        if (g_tlopen_fail_ecode) {
            u32 error = g_tlopen_fail_ecode;
            g_tlopen_fail_ecode = 0;
            if (resp_cap < 11) return -1;
            resp[0] = 11; resp[1] = resp[2] = resp[3] = 0;
            resp[4] = P9_RLERROR;
            resp[5] = (u8)tag; resp[6] = (u8)(tag >> 8);
            for (int i = 0; i < 4; ++i) resp[7+i] = (u8)(error >> (8*i));
            return 11;
        }
        size_t total = P9_HDR_LEN + P9_QID_LEN + 4;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RLOPEN;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = P9_QTFILE;
        for (int i = 0; i < 4; i++) resp[8 + i] = (u8)(g_tlopen_vers >> (8 * i));
        { u64 qp = g_tlopen_path_ov ? g_tlopen_path_ov : 0x42u;
          for (int i = 0; i < 8; i++) resp[12 + i] = (u8)(qp >> (8 * i)); }
        resp[20] = 0; resp[21] = 0x10; resp[22] = 0; resp[23] = 0;     // iounit=4096
        return (int)total;
    }
    if (type == P9_TREAD) {
        // Capture the request offset (Tread body: fid@7, offset@11, count@19).
        if (req_len >= P9_HDR_LEN + 4 + 8 + 4)
            g_tread_req_offset = le64_at(req + 11);
        g_tread_seen++;
        g_tread_last_seq = g_wire_seq;
        if (req_len >= P9_HDR_LEN + 4) g_tread_fid = le32_at(req + 7);
        // Big-file mode (task-#44 aligned-read tests): a pattern file of
        // g_tread_file_size bytes, honoring offset + count (the client already
        // clamps count to the msize payload, 8169 -- the SAME non-page-multiple
        // stride shape as production's 131049). byte(o) = pattern below.
        if (g_tread_file_size) {
            u64 off = le64_at(req + 11);
            u32 cnt = le32_at(req + 19);
            u64 rem = (off < g_tread_file_size) ? g_tread_file_size - off : 0;
            u32 n = (cnt < rem) ? cnt : (u32)rem;
            if (g_tread_clamp_once) {
                if (n > g_tread_clamp_once) n = g_tread_clamp_once;
                g_tread_clamp_once = 0;
            }
            size_t btotal = P9_HDR_LEN + 4 + n;
            if (resp_cap < btotal) return -1;
            resp[0] = (u8)(btotal & 0xff); resp[1] = (u8)((btotal >> 8) & 0xff);
            resp[2] = (u8)((btotal >> 16) & 0xff); resp[3] = 0;
            resp[4] = P9_RREAD;
            resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
            resp[7] = (u8)(n & 0xff); resp[8] = (u8)((n >> 8) & 0xff);
            resp[9] = (u8)((n >> 16) & 0xff); resp[10] = (u8)((n >> 24) & 0xff);
            for (u32 i = 0; i < n; i++) {
                u64 o = off + i;
                resp[11 + i] = (u8)((o * 131u) ^ (o >> 8));
            }
            return (int)btotal;
        }
        // Respond with 5-byte payload "hello".
        const u8 payload[] = {'h','e','l','l','o'};
        size_t total = P9_HDR_LEN + 4 + sizeof(payload);
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RREAD;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)sizeof(payload); resp[8] = 0; resp[9] = 0; resp[10] = 0;
        for (size_t i = 0; i < sizeof(payload); i++) resp[11 + i] = payload[i];
        return (int)total;
    }
    if (type == P9_TWRITE) {
        // Echo accepted count = requested count.
        if (req_len < P9_HDR_LEN + 4 + 8 + 4) return -1;
        // Capture the request offset (Twrite body: fid@7, offset@11, count@19).
        g_twrite_req_offset = le64_at(req + 11);
        u32 count = (u32)req[P9_HDR_LEN + 4 + 8]
                  | ((u32)req[P9_HDR_LEN + 4 + 8 + 1] << 8)
                  | ((u32)req[P9_HDR_LEN + 4 + 8 + 2] << 16)
                  | ((u32)req[P9_HDR_LEN + 4 + 8 + 3] << 24);
        // F1 wb witnesses: count + seq + offset log + payload capture /
        // pattern verify + the fail-once injection (payload at req+23).
        g_twrite_seen++;
        g_twrite_last_seq = g_wire_seq;
        if (g_twrite_log_n < 8) g_twrite_off_log[g_twrite_log_n++] = g_twrite_req_offset;
        if (g_twrite_fail_ecode && (!g_twrite_fail_at || g_twrite_fail_at == g_twrite_log_n)) {
            u32 ec = g_twrite_fail_ecode;
            g_twrite_fail_ecode = 0;
            size_t etotal = P9_HDR_LEN + 4;
            if (resp_cap < etotal) return -1;
            resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
            resp[4] = P9_RLERROR;
            resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
            resp[7] = (u8)(ec & 0xff);        resp[8] = (u8)((ec >> 8) & 0xff);
            resp[9] = (u8)((ec >> 16) & 0xff); resp[10] = (u8)((ec >> 24) & 0xff);
            return (int)etotal;
        }
        if (g_twrite_cap_buf && count <= WB_CAP_BUF_SZ &&
            req_len >= (size_t)23 + count) {
            for (u32 i = 0; i < count; i++) g_twrite_cap_buf[i] = req[23 + i];
            g_twrite_cap_len = count;
            g_twrite_cap_off = g_twrite_req_offset;
        }
        if (g_twrite_pat_on && req_len >= (size_t)23 + count) {
            for (u32 i = 0; i < count && g_twrite_pat_ok; i++)
                if (req[23 + i] != wb_pat(g_twrite_req_offset + i))
                    g_twrite_pat_ok = false;
        }
        if (g_twrite_piece && count > g_twrite_piece) count = g_twrite_piece;
        g_twrite_total += count;
        size_t total = P9_HDR_LEN + 4;
        if (resp_cap < total) return -1;
        resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RWRITE;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)(count & 0xff);
        resp[8] = (u8)((count >> 8) & 0xff);
        resp[9] = (u8)((count >> 16) & 0xff);
        resp[10] = (u8)((count >> 24) & 0xff);
        return (int)total;
    }
    if (type == P9_TLCREATE) {
        g_tlcreate_seen++;                        // #50: arrival counter
        // Tlcreate body: fid[4] name[s] flags[4] mode[4] gid[4].
        if (req_len >= (size_t)P9_HDR_LEN + 6) {
            size_t go = (size_t)P9_HDR_LEN + 6 + ((u32)req[11] | ((u32)req[12] << 8)) + 8;
            if (req_len >= go + 4) g_create_gid = le32_at(req + go);
            if (req_len >= go)     g_create_mode = le32_at(req + go - 4);
            if (req_len >= go)     g_create_flags = le32_at(req + go - 8);
        }
        if (g_tlcreate_fail_ecode) {              // #99: inject an Rlerror (e.g. EEXIST)
            u32 ec = g_tlcreate_fail_ecode;
            g_tlcreate_fail_ecode = 0;
            size_t etotal = P9_HDR_LEN + 4;
            if (resp_cap < etotal) return -1;
            resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
            resp[4] = P9_RLERROR;
            resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
            resp[7] = (u8)(ec & 0xff);        resp[8] = (u8)((ec >> 8) & 0xff);
            resp[9] = (u8)((ec >> 16) & 0xff); resp[10] = (u8)((ec >> 24) & 0xff);
            return (int)etotal;
        }
        // Rlcreate = qid(13) + iounit(4), same shape as Rlopen. path 0x77
        // distinguishes a created file's qid from a walked/opened one.
        size_t total = P9_HDR_LEN + P9_QID_LEN + 4;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RLCREATE;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = P9_QTFILE;
        for (int i = 0; i < 4; i++) resp[8 + i] = 0;
        resp[12] = 0x77; for (int i = 1; i < 8; i++) resp[12 + i] = 0;
        resp[20] = 0; resp[21] = 0x10; resp[22] = 0; resp[23] = 0;     // iounit=4096
        return (int)total;
    }
    if (type == P9_TMKDIR) {
        g_mkdir_seen++;
        struct Thread *mt = current_thread();
        struct FidPayer *mp = mt && mt->proc ? proc_fid_payer(mt->proc) : NULL;
        g_mkdir_fids = mp ? __atomic_load_n(&mp->count, __ATOMIC_RELAXED) : 0;
        // Tmkdir body: dfid[4] name[s] mode[4] gid[4].
        if (req_len >= (size_t)P9_HDR_LEN + 6) {
            size_t go = (size_t)P9_HDR_LEN + 6 + ((u32)req[11] | ((u32)req[12] << 8)) + 4;
            if (req_len >= go + 4) g_create_gid = le32_at(req + go);
            if (req_len >= go)     g_create_mode = le32_at(req + go - 4);
        }
        if (g_mkdir_fail_ecode) {
            u32 ec = g_mkdir_fail_ecode;
            g_mkdir_fail_ecode = 0;
            return lock_rlerror(resp, resp_cap, tag, ec);
        }
        // Rmkdir = qid(13). path 0x55 distinguishes a mkdir'd dir.
        size_t total = P9_HDR_LEN + P9_QID_LEN;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RMKDIR;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = P9_QTDIR;
        for (int i = 0; i < 4; i++) resp[8 + i] = 0;
        resp[12] = 0x55; for (int i = 1; i < 8; i++) resp[12 + i] = 0;
        return (int)total;
    }
    if (type == P9_TFSYNC) {
        g_tfsync_last_seq = g_wire_seq;   // F1 wb ordering witness
        g_tfsync_seen++;
        if (req_len >= (size_t)P9_HDR_LEN + 4) g_tfsync_fid = le32_at(req + 7);
        if (g_tfsync_fail_ecode) {
            u32 ec = g_tfsync_fail_ecode;
            g_tfsync_fail_ecode = 0;
            return lock_rlerror(resp, resp_cap, tag, ec);
        }
        // Rfsync = header only (empty body).
        if (resp_cap < P9_HDR_LEN) return -1;
        resp[0] = 7; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RFSYNC;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        return (int)P9_HDR_LEN;
    }
    if (type == P9_TREADDIR) {
        // Capture the request offset (Treaddir body: fid@7, offset@11, count@19).
        if (req_len >= P9_HDR_LEN + 4 + 8 + 4)
            g_readdir_req_offset = le64_at(req + 11);
        // Rreaddir = count(4 LE) + data. One dirent, "foo" unless a test names
        // another: qid(13) + offset(8 LE, cookie=1) + dtype(1) + name_len(2 LE)
        // + the name = 27 bytes for "foo".
        const u8 *nm = g_rd_name;
        u32 nmlen = g_rd_name_len;
        u32 dcount = (u32)(P9_QID_LEN + 8 + 1 + 2 + nmlen);
        size_t total = P9_HDR_LEN + 4 + dcount;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = (u8)((total >> 8) & 0xff);
        resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RREADDIR;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)(dcount & 0xff); resp[8] = (u8)((dcount >> 8) & 0xff);
        resp[9] = 0; resp[10] = 0;
        size_t o = 11;
        // qid (13): type(1) + version(4) + path(8 = 0xAB)
        resp[o++] = P9_QTFILE;
        for (int i = 0; i < 4; i++) resp[o++] = 0;
        resp[o++] = 0xAB; for (int i = 1; i < 8; i++) resp[o++] = 0;
        // offset cookie (8 LE) = 1
        resp[o++] = 1; for (int i = 1; i < 8; i++) resp[o++] = 0;
        // dirent type (1)
        resp[o++] = 8;
        // name_len (2 LE), then the name
        resp[o++] = (u8)(nmlen & 0xff); resp[o++] = (u8)(nmlen >> 8);
        for (u32 i = 0; i < nmlen; i++) resp[o++] = nm[i];
        return (int)total;
    }
    if (type == P9_TRENAMEAT) {
        if (g_renameat_fail_ecode) {          // #80: inject an Rlerror (e.g. ENOTEMPTY)
            u32 ec = g_renameat_fail_ecode;
            g_renameat_fail_ecode = 0;
            size_t etotal = P9_HDR_LEN + 4;
            if (resp_cap < etotal) return -1;
            resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
            resp[4] = P9_RLERROR;
            resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
            resp[7] = (u8)(ec & 0xff);         resp[8] = (u8)((ec >> 8) & 0xff);
            resp[9] = (u8)((ec >> 16) & 0xff); resp[10] = (u8)((ec >> 24) & 0xff);
            return (int)etotal;
        }
        // Rrenameat = header only (empty body), like Rfsync.
        if (resp_cap < P9_HDR_LEN) return -1;
        resp[0] = 7; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RRENAMEAT;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        return (int)P9_HDR_LEN;
    }
    if (type == P9_TUNLINKAT) {
        if (g_unlinkat_fail_ecode) {
            u32 ec = g_unlinkat_fail_ecode;
            g_unlinkat_fail_ecode = 0;
            size_t etotal = P9_HDR_LEN + 4;
            if (resp_cap < etotal) return -1;
            resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
            resp[4] = P9_RLERROR;
            resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
            resp[7] = (u8)(ec & 0xff);        resp[8] = (u8)((ec >> 8) & 0xff);
            resp[9] = (u8)((ec >> 16) & 0xff); resp[10] = (u8)((ec >> 24) & 0xff);
            return (int)etotal;
        }
        // Runlinkat = header only (empty body).
        if (resp_cap < P9_HDR_LEN) return -1;
        resp[0] = 7; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RUNLINKAT;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        return (int)P9_HDR_LEN;
    }
    if (type == P9_TGETATTR) {
        g_tgetattr_seen++;
        if (g_ga_kill_proc) {        // a death that arrives while the request is on the wire
            __atomic_store_n(&g_ga_kill_proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
            g_ga_kill_proc = NULL;
        }
        if (g_ga_event_path) {
            u64 ep = g_ga_event_path;
            g_ga_event_path = 0;
            larder_attr_invalidate(&fx_client()->larder, ep);
        }
        if (g_ga_lands) {
            run_lands(g_ga_lands, g_ga_forgets);
            g_ga_lands = NULL;
        }
        if (req_len >= P9_HDR_LEN + 4) g_tgetattr_fid = le32_at(req + 7);
        if (req_len >= P9_HDR_LEN + 4 + 8) g_tgetattr_mask = le64_at(req + 11);
        if (g_ga_fail_ecode) {
            u32 ec = g_ga_fail_ecode;
            size_t etotal = P9_HDR_LEN + 4;
            if (resp_cap < etotal) return -1;
            resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
            resp[4] = P9_RLERROR;
            resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
            resp[7] = (u8)(ec & 0xff);         resp[8] = (u8)((ec >> 8) & 0xff);
            resp[9] = (u8)((ec >> 16) & 0xff); resp[10] = (u8)((ec >> 24) & 0xff);
            return (int)etotal;
        }
        // Rgetattr body: valid(8)+qid(13)+mode(4)+uid(4)+gid(4)+15*u64 = 153.
        // Distinguishable mode/uid/gid so the test can prove dev9p_stat_native
        // maps them into struct t_stat.
        size_t total = P9_HDR_LEN + 8 + P9_QID_LEN + 4 + 4 + 4 + 15 * 8;  // 160
        if (resp_cap < total) return -1;
        for (size_t i = 0; i < total; i++) resp[i] = 0;
        resp[0] = (u8)(total & 0xff); resp[1] = (u8)((total >> 8) & 0xff);
        resp[4] = P9_RGETATTR;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        size_t o = P9_HDR_LEN;
        for (int b = 0; b < 8; b++) resp[o + b] = (u8)(g_ga_valid >> (8 * b));
        o += 8;                                              // valid (BASIC unless a test narrows it)
        resp[o] = P9_QTFILE;                                 // qid (path 0x33 unless a test sets it)
        for (int b = 0; b < 4; b++) resp[o + 1 + b] = (u8)(g_ga_vers >> (8 * b));
        o += 1 + 4;
        for (int b = 0; b < 8; b++) resp[o + b] = (u8)(g_ga_path >> (8 * b));
        o += 8;
        { u32 m = g_ga_mode;                                 // mode (S_IFREG|0644 unless a test sets it)
          resp[o] = (u8)m; resp[o + 1] = (u8)(m >> 8);
          resp[o + 2] = (u8)(m >> 16); resp[o + 3] = (u8)(m >> 24); o += 4; }
        resp[o] = 0x34; resp[o + 1] = 0x12; o += 4;          // uid = 0x1234
        { u32 g = g_ga_gid;                                  // gid (0x5678 unless a test sets it)
          resp[o] = (u8)g; resp[o + 1] = (u8)(g >> 8);
          resp[o + 2] = (u8)(g >> 16); resp[o + 3] = (u8)(g >> 24); o += 4; }
        resp[o] = 1; o += 8;                                 // nlink = 1
        o += 8;                                              // rdev = 0
        { u64 n = g_ga_follows ? g_twrite_total : 0x100u;    // size
          for (int b = 0; b < 8; b++) resp[o + b] = (u8)(n >> (8 * b));
          o += 8; }
        resp[o] = 0x00; resp[o + 1] = 0x10; o += 8;          // blksize = 4096
        resp[o] = 1; o += 8;                                 // blocks = 1
        if (g_ga_follows) resp[o + 2 * 8] = (u8)g_twrite_seen;   // mtime_sec, behind atime's two
        o += 8 * 8;                                          // a/m/c/b times
        for (int b = 0; b < 8; b++) resp[o + b] = (u8)(g_ga_gen >> (8 * b));
        o += 8 + 8;                                          // gen; data_version = 0
        (void)o;                                             // o == total here
        return (int)total;
    }
    if (type == P9_TWALKGETATTR) {
        g_wga_seen++;
        g_wga_last_seq = g_wire_seq;
        if (req_len >= P9_HDR_LEN + 4 + 4 + 8) {
            g_wga_newfid = le32_at(req + 11);
            if (g_wga_newfid_n < 4) g_wga_newfids[g_wga_newfid_n++] = g_wga_newfid;
            g_wga_mask   = le64_at(req + 15);
        }
        // Inject an Rlerror for the fused walk, so a test can drive the
        // capability latch by ERRNO. A foreign server that does not implement
        // message 140 answers here, and WHICH code it picks is not ours to
        // choose -- npxf says EOPNOTSUPP, our native servers say ENOSYS.
        if (g_race_kfid_priv) {
            __atomic_store_n(&g_race_kfid_priv->co_kfid, g_race_fid, __ATOMIC_RELEASE);
            g_race_kfid_priv = NULL;
        }
        if (g_wga_lerror_ecode) {
            u32 ec = g_wga_lerror_ecode;
            g_wga_lerror_ecode = 0;                   // one-shot, like the siblings
            size_t etotal = P9_HDR_LEN + 4;
            if (resp_cap < etotal) return -1;
            resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
            resp[4] = P9_RLERROR;
            resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
            resp[7] = (u8)(ec & 0xff);         resp[8] = (u8)((ec >> 8) & 0xff);
            resp[9] = (u8)((ec >> 16) & 0xff); resp[10] = (u8)((ec >> 24) & 0xff);
            return (int)etotal;
        }
        // POUNCE: Rwalkgetattr = nwqid(2) + nwqid * getattr_body(153). Echo
        // the requested component count (or one fewer under g_wga_partial --
        // the session layer then leaves newfid unbound). Body offsets:
        // hdr(7) + fid(4) + newfid(4) + request_mask(8) = 23; nwname at 23.
        if (req_len < P9_HDR_LEN + 4 + 4 + 8 + 2) return -1;
        u16 nwname = (u16)req[23] | ((u16)req[24] << 8);
        u16 nwqid  = nwname;
        if (g_dev9p_wga_partial && nwqid > 0) nwqid--;
        else if (g_dev9p_wga_partial_n > 0 && nwqid > 0) {   // #50: one-shot
            nwqid--;
            g_dev9p_wga_partial_n--;
        }
        size_t total = P9_HDR_LEN + 2 + (size_t)nwqid * P9_WGA_BODY_LEN;
        if (resp_cap < total) return -1;
        for (size_t i = 0; i < total; i++) resp[i] = 0;
        resp[0] = (u8)(total & 0xff); resp[1] = (u8)((total >> 8) & 0xff);
        resp[4] = P9_RWALKGETATTR;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)(nwqid & 0xff); resp[8] = (u8)((nwqid >> 8) & 0xff);
        for (u16 e = 0; e < nwqid; e++) {
            size_t o = P9_HDR_LEN + 2 + (size_t)e * P9_WGA_BODY_LEN;
            resp[o] = 0xff; resp[o + 1] = 0x07;              // valid = BASIC,
            if ((g_wga_mask & P9_GETATTR_GEN) && !g_wga_no_gen)
                resp[o + 1] |= 0x10;                         // + GEN when asked
            o += 8;
            resp[o] = g_wga_type_ov ? g_wga_type_ov : P9_QTFILE;   // qid.type
            { u32 v = g_wga_vers_ov;                         // qid.version
              resp[o + 1] = (u8)v;         resp[o + 2] = (u8)(v >> 8);
              resp[o + 3] = (u8)(v >> 16); resp[o + 4] = (u8)(v >> 24); }
            o += 1 + 4;
            resp[o] = (u8)(g_wga_path_base + e); o += 8;    // qid.path
            { u32 m = g_ga_mode;                             // mode
              resp[o] = (u8)m; resp[o + 1] = (u8)(m >> 8);
              resp[o + 2] = (u8)(m >> 16); resp[o + 3] = (u8)(m >> 24); o += 4; }
            resp[o] = 0x11; resp[o + 1] = 0x11; o += 4;      // uid = 0x1111
            resp[o] = 0x22; resp[o + 1] = 0x22; o += 4;      // gid = 0x2222
            resp[o] = 1; o += 8;                             // nlink
            o += 8;                                          // rdev
            if (g_wga_size_ov_on) {                          // size (overridden)
                u64 sz = g_wga_size_ov;
                for (int b = 0; b < 8; b++) resp[o + b] = (u8)(sz >> (8 * b));
                o += 8;
            } else {
                resp[o] = (u8)e; resp[o + 1] = 0x02; o += 8; // size = 0x200 + e
            }
            resp[o] = 0x00; resp[o + 1] = 0x10; o += 8;      // blksize = 4096
            o += 8 + 8 * 8;                                  // blocks + a/m/c/b times = 0
            for (int b = 0; b < 8; b++) resp[o + b] = (u8)(g_ga_gen >> (8 * b));   // gen; dv = 0
        }
        return (int)total;
    }
    if (type == P9_TSETATTR) {
        g_tsetattr_last_seq = g_wire_seq;
        // Capture the request's valid/mode/uid/gid (Tsetattr body: fid@7,
        // valid@11, mode@15, uid@19, gid@23) so the test asserts the
        // T_WSTAT_* mask + values reached the wire.
        if (req_len >= P9_HDR_LEN + 4 + 4 + 4 + 4 + 4 + 8) {
            g_setattr_fid   = le32_at(req + 7);
            g_setattr_valid = le32_at(req + 11);
            g_setattr_mode  = le32_at(req + 15);
            g_setattr_uid   = le32_at(req + 19);
            g_setattr_gid   = le32_at(req + 23);
            g_setattr_size  = le64_at(req + 27);
        }
        if (req_len >= P9_HDR_LEN + 4 + 4 + 4 + 4 + 4 + 8 + 4 * 8) {
            g_setattr_atime_sec  = le64_at(req + 35);
            g_setattr_atime_nsec = le64_at(req + 43);
            g_setattr_mtime_sec  = le64_at(req + 51);
            g_setattr_mtime_nsec = le64_at(req + 59);
        }
        if (g_setattr_fail_ecode) {
            u32 ec = g_setattr_fail_ecode;
            size_t etotal = P9_HDR_LEN + 4;
            if (resp_cap < etotal) return -1;
            resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
            resp[4] = P9_RLERROR;
            resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
            resp[7] = (u8)(ec & 0xff);         resp[8] = (u8)((ec >> 8) & 0xff);
            resp[9] = (u8)((ec >> 16) & 0xff); resp[10] = (u8)((ec >> 24) & 0xff);
            return (int)etotal;
        }
        // Rsetattr = header only (empty body).
        if (resp_cap < P9_HDR_LEN) return -1;
        resp[0] = 7; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RSETATTR;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        return (int)P9_HDR_LEN;
    }
    if (type == P9_TLOCK) {
        // Tlock body: fid@7 type@11 flags@12 start@16 length@24 proc_id@32
        // client_id@36 (len:u16 + bytes).
        if (req_len < P9_HDR_LEN + 4 + 1 + 4 + 8 + 8 + 4 + 2) return -1;
        g_tlock_seen++;
        g_tlock_last_seq = g_wire_seq;
        g_tlock_fid     = le32_at(req + 7);
        g_tlock_type    = req[11];
        g_tlock_flags   = le32_at(req + 12);
        g_tlock_start   = le64_at(req + 16);
        g_tlock_len     = le64_at(req + 24);
        g_tlock_proc_id = le32_at(req + 32);
        g_tlock_cid_len = (u16)(req[36] | ((u16)req[37] << 8));
        for (u16 i = 0; i < g_tlock_cid_len && i < sizeof(g_tlock_client); i++)
            g_tlock_client[i] = req[38 + i];
        if (g_tlock_fail_ecode)
            return lock_rlerror(resp, resp_cap, tag, g_tlock_fail_ecode);
        if (resp_cap < P9_HDR_LEN + 1) return -1;
        resp[0] = 8; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RLOCK;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = g_tlock_status;
        return 8;
    }
    if (type == P9_TGETLOCK) {
        // Tgetlock body: fid@7 type@11 start@12 length@20 proc_id@28
        // client_id@32.
        if (req_len < P9_HDR_LEN + 4 + 1 + 8 + 8 + 4 + 2) return -1;
        g_tgetlock_seen++;
        g_tgetlock_fid   = le32_at(req + 7);
        g_tgetlock_type  = req[11];
        g_tgetlock_start = le64_at(req + 12);
        g_tgetlock_len   = le64_at(req + 20);
        g_tgetlock_proc_id = le32_at(req + 28);
        g_tgetlock_cid_len = (u16)(req[32] | ((u16)req[33] << 8));
        if (g_tgetlock_fail_ecode)
            return lock_rlerror(resp, resp_cap, tag, g_tgetlock_fail_ecode);
        // Rgetlock: type@7 start@8 length@16 proc_id@24 client_id@28 ("srv").
        size_t total = P9_HDR_LEN + 1 + 8 + 8 + 4 + 2 + 3;
        if (resp_cap < total) return -1;
        resp[0] = (u8)total; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RGETLOCK;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = g_gl_type;
        for (int i = 0; i < 8; i++) resp[8 + i]  = (u8)(g_gl_start >> (8 * i));
        for (int i = 0; i < 8; i++) resp[16 + i] = (u8)(g_gl_len >> (8 * i));
        resp[24] = 7; resp[25] = 0; resp[26] = 0; resp[27] = 0;
        resp[28] = 3; resp[29] = 0;
        resp[30] = 's'; resp[31] = 'r'; resp[32] = 'v';
        return (int)total;
    }
    return -1;
}

// A FIFO server answers a Tflush, after any reply it already sent.
static int dev9p_fifo_responder(void *ctx, const u8 *req, size_t req_len,
                                u8 *resp, size_t resp_cap) {
    if (req_len >= P9_HDR_LEN && req[4] == P9_TFLUSH) {
        if (resp_cap < P9_HDR_LEN) return -1;
        resp[0] = (u8)P9_HDR_LEN; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = (u8)P9_RFLUSH;
        resp[5] = req[5]; resp[6] = req[6];
        return (int)P9_HDR_LEN;
    }
    return dev9p_responder(ctx, req, req_len, resp, resp_cap);
}

// Helper: drive a client through handshake against the canonical
// responder, returning a Spoor at the bound root; over the FIFO if `fifo`.
static struct Spoor *open_client_and_root(bool fifo) {
    server_says_the_usual();
    g_on_mq = fifo;
    struct p9_transport_ops ops;
    if (fifo) {
        if (p9_mq_loopback_init(fx_mq(), dev9p_fifo_responder, NULL) != 0) return NULL;
        ops = p9_mq_loopback_ops_for(fx_mq());
    } else {
        if (p9_loopback_init(&g_loopback, fx_loopback_resp(), DEV9P_FRAME,
                                dev9p_responder, NULL) != 0) return NULL;
        ops = p9_loopback_ops_for(&g_loopback);
    }
    if (p9_client_init(fx_client(), /*root_fid=*/0, 8192, ops,
                          fx_recv_buf(), DEV9P_FRAME) != 0) return NULL;
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    if (p9_client_handshake(fx_client(), uname, sizeof(uname),
                              aname, sizeof(aname), 0) != 0) return NULL;
    return dev9p_attach_client(fx_client(), /*root_fid=*/0);
}

static struct Spoor *make_open_client_and_root(void) {
    return open_client_and_root(false);
}

// Tear down helper: release the root Spoor + destroy the client.
static void teardown(struct Spoor *root) {
    spoor_clunk(root);
    p9_client_destroy(fx_client());
    if (g_on_mq) p9_mq_loopback_destroy(fx_mq());
    else         p9_loopback_destroy(&g_loopback);
    g_on_mq = false;
}

// =============================================================================
// Tests.
// =============================================================================

void test_dev9p_registered(void) {
    struct Dev *d = dev_lookup_by_dc(DEV9P_DC);
    TEST_ASSERT(d == &dev9p,
                 "dev9p registered in bestiary with dc='9'");
    TEST_ASSERT(d->walk != NULL && d->open != NULL && d->read != NULL &&
                 d->write != NULL && d->close != NULL,
                 "dev9p vtable slots are populated");
}

void test_dev9p_qid_type_from_wire(void) {
    TEST_ASSERT(qid_type_p9_to_kernel(P9_QTAPPEND) == QTAPPEND,
                 "an append-only qid reaches the Spoor as QTAPPEND");
    TEST_ASSERT(qid_type_p9_to_kernel(P9_QTDIR | P9_QTSYMLINK | P9_QTPOLL) ==
                 (QTDIR | QTSYMLINK | QTPOLL),
                 "the other carried bits still map one to one");
    TEST_ASSERT(qid_type_p9_to_kernel(0x20u) == 0,
                 "EXCL is not carried");
}

// Vote 114: a dev9p file is versioned content only once its session has proven
// it (the Larder's L1e latch); until then, and for a server that never does,
// every mapping of it is private.
void test_dev9p_content_versioned_follows_latch(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    TEST_ASSERT(dev9p.content_versioned != NULL, "dev9p answers per session");
    bool was = __atomic_load_n(&fx_client()->cacheable, __ATOMIC_RELAXED);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    TEST_ASSERT(!dev9p.content_versioned(root), "an unproven session is not versioned content");
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    TEST_ASSERT(dev9p.content_versioned(root), "a latched session is");
    __atomic_store_n(&fx_client()->cacheable, was, __ATOMIC_RELAXED);
    teardown(root);
}

void test_dev9p_attach_client_root_spoor(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL,             "root Spoor allocated");
    TEST_EXPECT_EQ((u64)root->dc, (u64)DEV9P_DC, "root Spoor's dc = '9'");
    TEST_ASSERT(root->aux != NULL,        "root has aux populated");
    teardown(root);
}

void test_dev9p_walk_one_component(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");

    struct Spoor *nc = spoor_clone(root);
    TEST_ASSERT(nc != NULL, "clone target");

    const char *name = "etc";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    TEST_ASSERT(w != NULL, "walk returned a Walkqid");
    TEST_EXPECT_EQ((u64)w->nqid, (u64)1, "1 qid back");
    TEST_ASSERT(w->spoor == nc, "Walkqid carries nc");
    TEST_ASSERT(nc->aux != NULL && nc->aux != root->aux,
                "nc has its own priv (not shared with root)");

    walkqid_free(w);
    spoor_clunk(nc);
    teardown(root);
}

void test_dev9p_walk_clone(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");

    struct Spoor *nc = spoor_clone(root);
    TEST_ASSERT(nc != NULL, "clone target");

    // nname=0 → walk-clone shape (no path components).
    struct Walkqid *w = dev9p.walk(root, nc, NULL, 0);
    TEST_ASSERT(w != NULL, "clone walk returned Walkqid");
    TEST_EXPECT_EQ((u64)w->nqid, (u64)0, "clone returns 0 qids");
    TEST_ASSERT(nc->aux != NULL && nc->aux != root->aux,
                "nc has its own priv");

    walkqid_free(w);
    spoor_clunk(nc);
    teardown(root);
}

void test_dev9p_open_lopens_fid(void) {
    struct Spoor *root = make_open_client_and_root();
    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    TEST_ASSERT(w != NULL, "walk to file");
    walkqid_free(w);

    struct Spoor *opened = dev9p.open(nc, 0);
    TEST_ASSERT(opened == nc,                  "open returns the Spoor");
    TEST_ASSERT((opened->flag & COPEN) != 0,   "COPEN flag set");
    TEST_EXPECT_EQ((u64)opened->qid.path, (u64)0x42,
                    "open updated qid from Rlopen response");

    spoor_clunk(nc);
    teardown(root);
}

// Preserve a real server resource refusal; clear stale errno on success and
// keep malformed/generic errors outside the syscall passthrough range.
void test_dev9p_open_errno(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *nc = spoor_clone(root);
    TEST_ASSERT(nc != NULL, "clone");
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    TEST_ASSERT(w != NULL, "walk");
    walkqid_free(w);
    g_tlopen_fail_ecode = 12;
    TEST_ASSERT(dev9p.open(nc, 0) == NULL, "ENOMEM open refused");
    TEST_EXPECT_EQ((u64)dev9p_open_errno(nc), (u64)(s64)-12, "preserve ENOMEM");
    TEST_ASSERT(dev9p.open(nc, 0) == nc, "retry succeeds");
    TEST_EXPECT_EQ((u64)dev9p_open_errno(nc), (u64)(s64)-1, "success clears errno");
    struct dev9p_priv *priv = dev9p_priv_of(nc);
    TEST_ASSERT(priv != NULL, "private state");
    priv->open_errno = -4096;
    TEST_EXPECT_EQ((u64)dev9p_open_errno(nc), (u64)(s64)-1, "invalid errno clamped");
    priv->open_errno = -1;
    TEST_EXPECT_EQ((u64)dev9p_open_errno(nc), (u64)(s64)-1, "generic error preserved");
    spoor_clunk(nc);
    teardown(root);
}

void test_dev9p_read_routes_through_client(void) {
    struct Spoor *root = make_open_client_and_root();
    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    walkqid_free(w);
    dev9p.open(nc, 0);

    u8 buf[64];
    long got = dev9p.read(nc, buf, 64, 0);
    TEST_EXPECT_EQ((u64)got, (u64)5,                  "read returned 5 bytes");
    TEST_ASSERT(buf[0] == 'h' && buf[4] == 'o',       "payload matches");

    spoor_clunk(nc);
    teardown(root);
}

void test_dev9p_write_routes_through_client(void) {
    struct Spoor *root = make_open_client_and_root();
    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    walkqid_free(w);
    dev9p.open(nc, 1);

    const u8 payload[] = {'w','r','i','t','e'};
    long acc = dev9p.write(nc, payload, (long)sizeof(payload), 0);
    TEST_EXPECT_EQ((u64)acc, (u64)sizeof(payload),
                    "write returned full accepted count");

    spoor_clunk(nc);
    teardown(root);
}

// #3 (Area F errno-rollout) regression: a 9P write/read error (Rlerror)
// must surface as the real negative -errno through dev9p, NOT collapse to
// -1 (== -EPERM, which mis-reported every Stratum write failure as a
// permission error -- the go-build's STM_ENOSPC -> EPERM cascade).
// g_io_error_ecode, when nonzero, makes the responder answer every
// Twrite/Tread with Rlerror(ecode); the handshake/walk/open/clunk ops
// delegate to the canonical responder so the fid is openable first.
static u32 g_io_error_ecode;

static int dev9p_io_error_responder(void *ctx, const u8 *req, size_t req_len,
                                     u8 *resp, size_t resp_cap) {
    if (req_len < P9_HDR_LEN) return -1;
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) < 0) return -1;
    if ((type == P9_TWRITE || type == P9_TREAD) && g_io_error_ecode != 0) {
        // Rlerror body: [ecode:u32]. Frame = [size:4][type=7][tag:2][ecode:4].
        size_t total = P9_HDR_LEN + 4;
        if (resp_cap < total) return -1;
        resp[0] = (u8)total; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RLERROR;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)(g_io_error_ecode & 0xff);
        resp[8] = (u8)((g_io_error_ecode >> 8) & 0xff);
        resp[9] = (u8)((g_io_error_ecode >> 16) & 0xff);
        resp[10] = (u8)((g_io_error_ecode >> 24) & 0xff);
        return (int)total;
    }
    return dev9p_responder(ctx, req, req_len, resp, resp_cap);
}

// A failed write may have landed, so it drops what the Larder said of the file.
void test_dev9p_write_failure_drops_larder(void) {
    g_io_error_ecode = 0;
    TEST_ASSERT(p9_loopback_init(&g_loopback, fx_loopback_resp(),
                                  DEV9P_FRAME,
                                  dev9p_io_error_responder, NULL) == 0,
                 "loopback init (error responder)");
    TEST_ASSERT(p9_client_init(fx_client(), /*root_fid=*/0, 8192,
                                p9_loopback_ops_for(&g_loopback),
                                fx_recv_buf(), DEV9P_FRAME) == 0,
                 "client init");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_ASSERT(p9_client_handshake(fx_client(), uname, sizeof(uname),
                                      aname, sizeof(aname), 0) == 0,
                 "handshake");
    struct Spoor *root = dev9p_attach_client(fx_client(), /*root_fid=*/0);
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    walkqid_free(w);
    dev9p.open(nc, 0);

    struct larder *l = &fx_client()->larder;
    u64 key = nc->qid.path;
    struct t_stat st;
    for (size_t i = 0; i < sizeof(st); i++) ((u8 *)&st)[i] = 0;
    st.mode = 0644;
    larder_attr_install(l, larder_gen_snapshot(l), key, /*cvers=*/1, &st, NULL);
    static const u8 pg[5] = { 'S', 'T', 'A', 'L', 'E' };
    larder_page_install(l, larder_gen_snapshot(l), key, /*page_index=*/0, /*cvers=*/1, pg, 5);
    struct t_stat attr; u8 probe[16]; u64 s0 = 0;
    TEST_ASSERT(larder_attr_serve(l, key, &attr, &s0), "the attr serves before the write");
    TEST_EXPECT_EQ((u64)larder_page_serve(l, key, 0, 0, 16, 1, probe, &s0), (u64)5,
                   "and the page");

    g_io_error_ecode = 28u;     // ENOSPC
    u8 wbuf[8] = {0};
    TEST_EXPECT_EQ((u64)dev9p.write(nc, wbuf, 8, 0), (u64)(-(long)28), "the write fails");
    g_io_error_ecode = 0;
    TEST_ASSERT(!larder_attr_serve(l, key, &attr, &s0), "the attr is gone");
    TEST_ASSERT(larder_page_serve(l, key, 0, 0, 16, 1, probe, &s0) == 0, "and the page");

    spoor_clunk(nc);
    teardown(root);
}

void test_dev9p_write_read_propagate_errno(void) {
    g_io_error_ecode = 0;
    TEST_ASSERT(p9_loopback_init(&g_loopback, fx_loopback_resp(),
                                  DEV9P_FRAME,
                                  dev9p_io_error_responder, NULL) == 0,
                 "loopback init (error responder)");
    TEST_ASSERT(p9_client_init(fx_client(), /*root_fid=*/0, 8192,
                                p9_loopback_ops_for(&g_loopback),
                                fx_recv_buf(), DEV9P_FRAME) == 0,
                 "client init");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_ASSERT(p9_client_handshake(fx_client(), uname, sizeof(uname),
                                      aname, sizeof(aname), 0) == 0,
                 "handshake");
    struct Spoor *root = dev9p_attach_client(fx_client(), /*root_fid=*/0);
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    walkqid_free(w);
    dev9p.open(nc, 0);

    // ENOSPC (28) -- the exact go-build `_pkg_.a` exhaustion ecode. Pre-#3
    // dev9p.write collapsed any rc!=0 to -1 (== -EPERM); post-#3 it
    // propagates the real -errno so userspace sees ENOSPC.
    g_io_error_ecode = 28u;     // ENOSPC
    u8 wbuf[8] = {0};
    long wr = dev9p.write(nc, wbuf, 8, 0);
    TEST_EXPECT_EQ((u64)wr, (u64)(-(long)28),
                    "dev9p.write propagates -ENOSPC (not the -1 collapse)");

    // EIO (5 == T_E_IO) on the read twin (dev9p_read had the same collapse).
    g_io_error_ecode = 5u;      // EIO
    u8 rbuf[8];
    long rd = dev9p.read(nc, rbuf, 8, 0);
    TEST_EXPECT_EQ((u64)rd, (u64)(-(long)5),
                    "dev9p.read propagates -EIO (not the -1 collapse)");

    g_io_error_ecode = 0;
    spoor_clunk(nc);
    teardown(root);
}

void test_dev9p_close_clunks_owned_fid(void) {
    struct Spoor *root = make_open_client_and_root();
    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    walkqid_free(w);
    // The walk took the lowest free number: the root holds 0.
    u32 wf = dev9p_priv_of(nc)->fid;
    TEST_EXPECT_EQ((u64)wf, (u64)1, "the walk's fid is the lowest free slot");

    // Capture inflight count before close (should be 0 — walk completed).
    size_t before = p9_session_inflight(&fx_client()->session);
    spoor_clunk(nc);
    // FID-LIFECYCLE async-clunk: dev9p_close fires the Tclunk FIRE-AND-FORGET.
    // The fid unbinds at SEND (I-11), but the Rclunk is NOT drained here -- the
    // tag stays outstanding until a later op's elected reader pumps it (I-10, the
    // #845 ownerless drain). The single-slot loopback has no later op, so the
    // deferred reply is verified by driving the reader pump explicitly (exactly
    // what the next real op does).
    TEST_ASSERT(!p9_session_fid_bound(&fx_client()->session, wf),
                 "the walk's fid is unbound at send (async-clunk)");
    size_t after_send = p9_session_inflight(&fx_client()->session);
    TEST_EXPECT_EQ((u64)after_send, (u64)(before + 1),
                    "async-clunk leaves the Tclunk outstanding (deferred, not synchronous)");
    (void)p9_client_reader_pump_ready(fx_client());
    size_t after_drain = p9_session_inflight(&fx_client()->session);
    TEST_EXPECT_EQ((u64)after_drain, (u64)before,
                    "the ownerless Rclunk drains via the reader pump (tag freed)");

    teardown(root);
}

void test_dev9p_close_does_not_clunk_root_fid(void) {
    struct Spoor *root = make_open_client_and_root();
    // Root's fid_owned is false; closing the root Spoor must not
    // clunk root_fid (the higher layer owns the lifecycle).
    TEST_ASSERT(p9_session_fid_bound(&fx_client()->session, 0),
                 "root fid bound after handshake");
    spoor_clunk(root);
    TEST_ASSERT(p9_session_fid_bound(&fx_client()->session, 0),
                 "root fid STILL bound after closing root Spoor "
                 "(close did NOT clunk; higher layer owns root_fid)");
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// dev9p.create file path (FS-mutation foundation, SYS_WALK_CREATE). Mirrors
// what sys_walk_create_handler does: clone the parent dir Spoor, clone-walk it
// so the clone carries its own fid at the parent, then create. dev9p_create
// drives Tlcreate (the responder's 0x77 qid) which both creates AND opens.
void test_dev9p_create_file(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *nc = spoor_clone(root);
    struct Walkqid *w = nc ? dev9p.walk(root, nc, NULL, 0) : NULL;   // clone-walk
    bool walked = w != NULL;
    if (w) walkqid_free(w);

    g_create_flags = 0xDEADBEEFu;
    struct Spoor *opened = walked ? dev9p.create(nc, "newfile", 1 /*OWRITE*/, 0644u, 1000u)
                                  : NULL;
    u32 flags = g_create_flags;
    bool copen = nc && (nc->flag & COPEN) != 0;
    u64 qpath = nc ? nc->qid.path : 0;

    // The fixtures go back before any assert: a red one leaves none behind. A
    // clone whose walk failed shares root's priv, so it is detached, not clunked.
    if (nc && walked) spoor_clunk(nc);
    else if (nc) { nc->aux = NULL; spoor_unref(nc); }
    teardown(root);

    TEST_ASSERT(nc != NULL, "clone target");
    TEST_ASSERT(walked, "clone-walk gave nc its own fid");
    TEST_ASSERT(opened == nc,                  "create(file) returns the Spoor");
    TEST_ASSERT(copen,                         "COPEN set after Tlcreate");
    TEST_EXPECT_EQ(qpath, (u64)0x77,           "qid taken from the Rlcreate response");
    // Round 3 F11: every create the kernel asks is exclusive.
    TEST_EXPECT_EQ((u64)flags, (u64)(01u | 0200u), "the Tlcreate asks O_WRONLY | O_EXCL");
}

// #99 (#102 errno-loss) regression: a Tlcreate the server rejects with
// Rlerror(EEXIST) must surface the REAL errno via dev9p_create_errno (a
// passthrough-range -T_E_EXIST), not the generic -1. sys_walk_create_handler
// returns exactly this, so EL0 (go's os.OpenFile(O_CREATE)) can tell "already
// exists" from a real failure and fall back to opening the file. Pre-fix
// dev9p_create collapsed every Rlerror to NULL and the handler returned a bare
// -1 (EPERM on go's seam / EIO on pouch) -- so dev9p_create_errno was 0 -> the
// accessor returned -1. Non-vacuous: reverting the create_errno record fails
// the EEXIST assertion.
void test_dev9p_create_errno_propagates_eexist(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *nc = spoor_clone(root);
    TEST_ASSERT(nc != NULL, "clone target");
    struct Walkqid *w = dev9p.walk(root, nc, NULL, 0);   // clone-walk
    TEST_ASSERT(w != NULL, "clone-walk gave nc its own fid");
    walkqid_free(w);

    // #99 F1 (holotype + SMP gate): a create-EEXIST must DROP the (parent,name)
    // dentry -- else a racing peer's Open->ENOENT->Create->EEXIST retry-Open serves
    // the stale NEGATIVE binding RPC-free (the file the server just proved exists),
    // and the open-or-create spuriously fails. Pre-seed a (parent,"dup") entry
    // (POSITIVE, so lookup can OBSERVE the drop; the real case is a NEGATIVE
    // Open-first miss -- the same larder_dentry_invalidate_name drops both).
    u64 parent_qid = nc->qid.path;   // nc shares root's qid; a failed Tlcreate never transitions it
    larder_dentry_install(&fx_client()->larder, larder_gen_snapshot(&fx_client()->larder),
                          parent_qid, "dup", 3, /*child=*/0xBEEFu, /*negative=*/false);
    u64 dchild = 0;
    TEST_ASSERT(larder_dentry_lookup(&fx_client()->larder, parent_qid, "dup", 3, &dchild),
                "(parent,dup) dentry present pre-create");

    g_tlcreate_fail_ecode = 17;   // EEXIST -- the racing/duplicate create case
    struct Spoor *opened = dev9p.create(nc, "dup", 1 /*OWRITE*/, 0644u, 1000u);
    TEST_ASSERT(opened == NULL, "create fails on server Rlerror(EEXIST)");
    TEST_EXPECT_EQ((u64)(s64)dev9p_create_errno(nc), (u64)(s64)(-17),
                   "the real -EEXIST is recorded + clamped for the handler (not -1)");
    TEST_ASSERT(!larder_dentry_lookup(&fx_client()->larder, parent_qid, "dup", 3, &dchild),
                "create-EEXIST invalidates the (parent,dup) dentry (F1: retry-Open sees the file)");

    spoor_clunk(nc);
    teardown(root);
}

// L1c regression (the create-reuse stale-serve, the stalk-2-e2e failure): a
// create at a qid.path that carries a STALE cached attr -- Stratum reused a
// just-freed ino, so the new file's qid.path had a prior occupant cached -- MUST
// invalidate that child, or the base X-check on the new file serves the old
// file's attr. The create path never runs walk_attrs (no revalidate-by-
// overwrite), so dev9p_create must invalidate the child explicitly. The
// responder mints 0x77 for the created file; pre-seed a bogus 0x77 entry and
// verify create drops it. FAILS pre-fix (create invalidated only the parent).
void test_dev9p_create_invalidates_reused_child(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *nc = spoor_clone(root);
    TEST_ASSERT(nc != NULL, "clone target");
    struct Walkqid *w = dev9p.walk(root, nc, NULL, 0);
    TEST_ASSERT(w != NULL, "clone-walk");
    walkqid_free(w);

    // Pre-seed a stale attr at qid.path 0x77 (the created file's qid), as if a
    // prior file at that reused ino was cached -- a FILE mode (no X-bit), which a
    // base X-check on the new dir/file would wrongly consult.
    struct t_stat stale;
    for (size_t i = 0; i < sizeof(stale); i++) ((u8 *)&stale)[i] = 0;
    stale.mode = 0644;
    larder_attr_install(&fx_client()->larder, larder_gen_snapshot(&fx_client()->larder),
                        0x77, /*cvers=*/1, &stale, NULL);
    struct t_stat probe; u64 s0 = 0;
    TEST_ASSERT(larder_attr_serve(&fx_client()->larder, 0x77, &probe, &s0),
                "stale child entry present pre-create");

    struct Spoor *opened = dev9p.create(nc, "newfile", 1 /*OWRITE*/, 0644u, 1000u);
    TEST_ASSERT(opened == nc, "create returns the Spoor");
    TEST_EXPECT_EQ((u64)nc->qid.path, (u64)0x77, "qid from Rlcreate");
    TEST_ASSERT(!larder_attr_serve(&fx_client()->larder, 0x77, &probe, &s0),
                "create invalidates the reused child's stale attr");

    spoor_clunk(nc);
    teardown(root);
}

// L1e (L1f audit F1): the reused-ino hazard applies to the child's PAGES exactly
// as to its attr. A create at a freed+reused qid.path can carry a stale prior-
// occupant page whose cvers collides with the fresh file's qid.version -- a
// collision the Thylacine tree cannot rule out (it depends on Stratum's fresh-
// inode si_cvers). dev9p_create must invalidate the child's pages, mirroring the
// attr defense above. Pre-seed a stale page at 0x77 (the created file's qid);
// verify create drops it. FAILS pre-fix (create invalidated the child's attr +
// the parent, never the child's pages -- the only page invalidate was
// dev9p_write).
void test_dev9p_create_invalidates_reused_child_pages(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *nc = spoor_clone(root);
    TEST_ASSERT(nc != NULL, "clone target");
    struct Walkqid *w = dev9p.walk(root, nc, NULL, 0);
    TEST_ASSERT(w != NULL, "clone-walk");
    walkqid_free(w);

    // Pre-seed a stale page at qid.path 0x77, page 0, cvers 1 -- as if a prior
    // file at that reused ino had a page cached.
    static const u8 stale_pg[5] = { 'S', 'T', 'A', 'L', 'E' };
    larder_page_install(&fx_client()->larder, larder_gen_snapshot(&fx_client()->larder),
                        0x77, /*page_index=*/0, /*cvers=*/1, stale_pg, 5);
    u8 probe[16]; u64 s0 = 0;
    TEST_EXPECT_EQ((u64)larder_page_serve(&fx_client()->larder, 0x77, 0, 0, 16,
                                          /*want_cvers=*/1, probe, &s0),
                   (u64)5, "stale child page present pre-create");

    struct Spoor *opened = dev9p.create(nc, "newfile", 1 /*OWRITE*/, 0644u, 1000u);
    TEST_ASSERT(opened == nc, "create returns the Spoor");
    TEST_EXPECT_EQ((u64)nc->qid.path, (u64)0x77, "qid from Rlcreate");
    TEST_EXPECT_EQ((u64)larder_page_serve(&fx_client()->larder, 0x77, 0, 0, 16, 1,
                                          probe, &s0),
                   (u64)0, "create invalidates the reused child's stale page");

    larder_destroy(&fx_client()->larder);
    spoor_clunk(nc);
    teardown(root);
}

// G3 (term-4): dev9p_create DOWNGRADES the parent-dir attr instead of dropping
// it -- a child create stales the parent's size/mtime/nlink/cvers but cannot
// edit its mode/uid/gid, so the perm-servable core must keep the resolver's
// intermediate-hop X-check RPC-free while a stat of the dir still refetches.
// Non-vacuous: with the pre-G3 call site (larder_attr_invalidate on the parent)
// the mid-hop walk serve fails on the attr miss.
void test_dev9p_create_downgrades_parent_attr(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *nc = spoor_clone(root);
    TEST_ASSERT(nc != NULL, "clone target");
    struct Walkqid *w = dev9p.walk(root, nc, NULL, 0);
    TEST_ASSERT(w != NULL, "clone-walk");
    walkqid_free(w);

    // Seed a synthetic chain that places the REAL parent (the fixture root, the
    // dir the create below mutates) as the MID hop of a 2-hop walk: a fake base
    // 0x500 -> "r" -> root, then root -> "sib" -> a fake sibling 0x600.
    struct larder *l = &fx_client()->larder;
    u64 parent = root->qid.path;
    u64 seq = larder_gen_snapshot(l);
    struct t_stat pa;
    for (size_t i = 0; i < sizeof(pa); i++) ((u8 *)&pa)[i] = 0;
    pa.mode = 040755; pa.qid_path = parent; pa.qid_vers = 1; pa.qid_type = 0x80;
    larder_attr_install(l, seq, parent, /*cvers=*/1, &pa, NULL);
    larder_dentry_install(l, seq, 0x500, "r", 1, parent, /*negative=*/false);
    struct t_stat sa;
    for (size_t i = 0; i < sizeof(sa); i++) ((u8 *)&sa)[i] = 0;
    sa.mode = 0644; sa.qid_path = 0x600; sa.qid_vers = 1; sa.qid_type = 0;
    larder_attr_install(l, seq, 0x600, /*cvers=*/1, &sa, NULL);
    larder_dentry_install(l, seq, parent, "sib", 3, 0x600, /*negative=*/false);

    const char *names[] = {"r", "sib"};
    size_t      lens[]  = {1, 3};
    struct t_stat sts[4];
    int nres = -1; bool miss = true;
    TEST_ASSERT(larder_walk_serve(l, 0x500, names, lens, 2, sts, &nres, &miss, NULL),
                "baseline 2-hop serve through the parent");

    struct Spoor *opened = dev9p.create(nc, "newfile", 1 /*OWRITE*/, 0644u, 1000u);
    TEST_ASSERT(opened == nc, "create returns the Spoor");

    // The parent attr survives as perm_only: the mid-hop walk still serves
    // (the sibling dentry preserved by L1d name-scoping; the perm core by G3)...
    nres = -1; miss = true;
    TEST_ASSERT(larder_walk_serve(l, 0x500, names, lens, 2, sts, &nres, &miss, NULL),
                "post-create the mid-hop X-check chain still serves");
    TEST_ASSERT(!miss, "not a cached miss");
    TEST_EXPECT_EQ(sts[0].mode, 040755u, "parent perm core served");
    TEST_EXPECT_EQ(fx_client()->larder.attr_downgrades, 1ull, "one downgrade counted");

    // ...while a stat of the parent refetches (perm_only misses attr_serve).
    struct t_stat probe; u64 s0 = 0;
    TEST_ASSERT(!larder_attr_serve(l, parent, &probe, &s0),
                "post-create a stat of the parent misses (times staled)");

    spoor_clunk(nc);
    teardown(root);
}

// -- G2: the dir-fid cache (docs/FID-LIFECYCLE-DESIGN.md section 4) ------------

// The full recycle: a bind-form walk to a DIR wires once; closing the unopened
// Spoor PARKS the fid (no Tclunk); the next bind-form walk of the same dir
// consumes the parked fid with ZERO wire ops; the minted Spoor drives a real
// by-name op; its close re-parks. Non-vacuous: without the consume the second
// walk wires (g_wga_seen bumps); without the donate the close clunks.
void test_dev9p_dirfid_consume_and_recycle(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    g_wga_seen = 0; g_clunk_seen = 0;
    g_wga_type_ov = P9_QTDIR; g_wga_path_base = 0x20;
    g_unlinkat_fail_ecode = 0;

    const char  *names[1] = { "d" };
    const size_t lens[1]  = { 1 };
    struct t_stat sts[4];

    // Walk 1: wire (populates the Larder chain + latches cacheable).
    struct Spoor *nc1 = spoor_clone(root);
    TEST_ASSERT(nc1 != NULL, "clone 1");
    struct Walkqid *w1 = dev9p.walk_attrs(root, nc1, names, lens, 1, sts);
    TEST_ASSERT(w1 != NULL && w1->spoor == nc1, "bind walk 1");
    TEST_EXPECT_EQ((u64)g_wga_seen, 1ull, "walk 1 wired");
    walkqid_free(w1);
    u64 parks0 = p9_session_park_events(&fx_client()->session);
    spoor_clunk(nc1);   // unopened dir fid -> PARKED, not clunked
    TEST_EXPECT_EQ((u64)g_clunk_seen, 0ull, "donate elides the clunk");
    TEST_EXPECT_EQ(p9_session_park_events(&fx_client()->session) - parks0, 1ull,
                   "a walk refused a slot can tell that a reclaim would find one more");

    // Walk 2: consumed from the cache -- zero wire ops.
    struct Spoor *nc2 = spoor_clone(root);
    TEST_ASSERT(nc2 != NULL, "clone 2");
    struct Walkqid *w2 = dev9p.walk_attrs(root, nc2, names, lens, 1, sts);
    TEST_ASSERT(w2 != NULL && w2->spoor == nc2, "bind walk 2 (consume)");
    TEST_EXPECT_EQ((u64)g_wga_seen, 1ull, "walk 2 did NOT wire (0-RT resolve)");
    TEST_EXPECT_EQ(nc2->qid.path, (u64)0x20, "consumed Spoor at the dir qid");
    walkqid_free(w2);

    // The consumed fid drives a real by-name op.
    TEST_ASSERT(dev9p.unlink != NULL, "unlink slot");
    TEST_EXPECT_EQ((u64)dev9p.unlink(nc2, "x", 0), 0ull,
                   "by-name op through the consumed fid");
    spoor_clunk(nc2);   // healthy, unopened -> re-parked
    TEST_EXPECT_EQ((u64)g_clunk_seen, 0ull, "re-donate elides the clunk again");

    g_wga_type_ov = 0; g_wga_path_base = 0x20;
    teardown(root);
}

// G3 x G2: a perm_only (downgraded) leaf serves the BIND-form consume -- its
// consumer reads only mode/uid/gid + qid, all fresh -- so a bind-walk TO a
// just-mutated dir is still a 0-RT resolve (the am_leaf=901 class). The QUERY
// form keeps refetching. Non-vacuous: without the leaf_perm_only out-param the
// serve bails and the walk wires.
void test_dev9p_dirfid_perm_only_leaf_consume(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    g_wga_seen = 0; g_clunk_seen = 0;
    g_wga_type_ov = P9_QTDIR; g_wga_path_base = 0x20;

    const char  *names[1] = { "d" };
    const size_t lens[1]  = { 1 };
    struct t_stat sts[4];

    struct Spoor *nc1 = spoor_clone(root);
    TEST_ASSERT(nc1 != NULL, "clone 1");
    struct Walkqid *w1 = dev9p.walk_attrs(root, nc1, names, lens, 1, sts);
    TEST_ASSERT(w1 != NULL, "bind walk 1");
    walkqid_free(w1);
    spoor_clunk(nc1);   // parked

    // The dir mutates (a child create's parent downgrade).
    larder_attr_downgrade(&fx_client()->larder, 0x20);

    struct Spoor *nc2 = spoor_clone(root);
    TEST_ASSERT(nc2 != NULL, "clone 2");
    struct Walkqid *w2 = dev9p.walk_attrs(root, nc2, names, lens, 1, sts);
    TEST_ASSERT(w2 != NULL && w2->spoor == nc2, "bind walk consumes");
    TEST_EXPECT_EQ((u64)g_wga_seen, 1ull,
                   "perm_only leaf still serves the bind consume (0-RT)");
    walkqid_free(w2);
    spoor_clunk(nc2);

    g_wga_type_ov = 0;
    teardown(root);
}

// G2 reuse-hazard, the create leg: a parked fid keyed by the qid the create
// RETURNS (an ino reuse) references a dead inode -- dev9p_create must drop +
// clunk it. Non-vacuous: without the create-drop no Tclunk fires here.
void test_dev9p_dirfid_create_reuse_drop(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    g_wga_seen = 0; g_clunk_seen = 0;
    g_wga_type_ov = P9_QTDIR; g_wga_path_base = 0x77;  // leaf qid == the create qid

    const char  *names[1] = { "d" };
    const size_t lens[1]  = { 1 };
    struct t_stat sts[4];

    struct Spoor *nc1 = spoor_clone(root);
    TEST_ASSERT(nc1 != NULL, "clone 1");
    struct Walkqid *w1 = dev9p.walk_attrs(root, nc1, names, lens, 1, sts);
    TEST_ASSERT(w1 != NULL, "bind walk");
    TEST_EXPECT_EQ(nc1->qid.path, (u64)0x77, "dir parked at qid 0x77");
    walkqid_free(w1);
    spoor_clunk(nc1);   // parked {0x77}
    TEST_EXPECT_EQ((u64)g_clunk_seen, 0ull, "parked, not clunked");

    // The create returns qid 0x77 (the fixture's fixed Rlcreate qid) -- the
    // parked fid now names a DEAD object and must die.
    struct Spoor *nc2 = spoor_clone(root);
    TEST_ASSERT(nc2 != NULL, "clone 2");
    struct Walkqid *w2 = dev9p.walk(root, nc2, NULL, 0);
    TEST_ASSERT(w2 != NULL, "clone-walk");
    walkqid_free(w2);
    struct Spoor *opened = dev9p.create(nc2, "newfile", 1 /*OWRITE*/, 0644u, 1000u);
    TEST_ASSERT(opened == nc2, "create");
    TEST_EXPECT_EQ((u64)g_clunk_seen, 1ull, "create dropped + clunked the parked fid");
    (void)p9_client_reader_pump_ready(fx_client());   // drain the async Rclunk

    g_wga_type_ov = 0; g_wga_path_base = 0x20;
    spoor_clunk(nc2);
    (void)p9_client_reader_pump_ready(fx_client());
    teardown(root);
}

// G2 reuse-hazard, the rmdir leg + the checked-out staleness gate. Leg 1: an
// unlink(REMOVEDIR) whose (parent, name) dentry names a PARKED dir drops +
// clunks the parked fid and invalidates the dead object's attr. Leg 2: the
// same rmdir landing while the dir's fid is CHECKED OUT logs the event, and
// the close's donate gate (larder_qid_staled_since over the G4 ring) CLUNKS
// instead of re-parking -- the stale fid never re-enters the cache.
void test_dev9p_dirfid_rmdir_drop_and_no_stale_repark(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    g_wga_seen = 0; g_clunk_seen = 0;
    g_wga_type_ov = P9_QTDIR; g_wga_path_base = 0x20;
    g_unlinkat_fail_ecode = 0;

    const char  *names[1] = { "d" };
    const size_t lens[1]  = { 1 };
    struct t_stat sts[4];

    // Leg 1: park, then rmdir by name -> the parked fid dies.
    struct Spoor *nc1 = spoor_clone(root);
    TEST_ASSERT(nc1 != NULL, "clone 1");
    struct Walkqid *w1 = dev9p.walk_attrs(root, nc1, names, lens, 1, sts);
    TEST_ASSERT(w1 != NULL, "bind walk 1");
    walkqid_free(w1);
    spoor_clunk(nc1);   // parked {0x20}
    TEST_EXPECT_EQ((u64)g_clunk_seen, 0ull, "parked");

    struct dev9p_priv *rootp = dev9p_priv_of(root);
    TEST_ASSERT(rootp != NULL, "root priv");
    TEST_EXPECT_EQ((u64)dev9p.unlink(root, "d", SYS_UNLINK_REMOVEDIR), 0ull,
                   "rmdir d");
    TEST_EXPECT_EQ((u64)g_clunk_seen, 1ull, "rmdir dropped + clunked the parked fid");
    (void)p9_client_reader_pump_ready(fx_client());
    struct t_stat probe; u64 s0 = 0;
    TEST_ASSERT(!larder_attr_serve(&fx_client()->larder, 0x20, &probe, &s0),
                "the dead object's attr invalidated (the donate-gate event)");

    // Leg 2: re-walk (checked out), rmdir mid-use, close -> clunk, not re-park.
    struct Spoor *nc2 = spoor_clone(root);
    TEST_ASSERT(nc2 != NULL, "clone 2");
    struct Walkqid *w2 = dev9p.walk_attrs(root, nc2, names, lens, 1, sts);
    TEST_ASSERT(w2 != NULL && w2->spoor == nc2, "bind walk 2 (wire)");
    TEST_EXPECT_EQ((u64)g_wga_seen, 2ull, "walk 2 wired (cache empty)");
    TEST_EXPECT_EQ((u64)dev9p.unlink(root, "d", SYS_UNLINK_REMOVEDIR), 0ull,
                   "rmdir d while its fid is checked out");
    u32 pre = g_clunk_seen;
    spoor_clunk(nc2);   // staled while out -> MUST clunk, never re-park
    TEST_EXPECT_EQ((u64)g_clunk_seen, (u64)pre + 1ull,
                   "a staled checked-out fid is clunked at close");
    (void)p9_client_reader_pump_ready(fx_client());

    g_wga_type_ov = 0;
    teardown(root);
}

// A forget says an op with no owner may have removed any directory, so a fid parked
// before it is no answer: the next take clunks it and goes to the wire. The control
// is dirfid_consume_and_recycle, the same walks with no forget.
void test_dev9p_dirfid_forget_outdates_parked(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    g_wga_seen = 0; g_clunk_seen = 0;
    g_wga_type_ov = P9_QTDIR; g_wga_path_base = 0x20;
    g_unlinkat_fail_ecode = 0;

    const char  *names[1] = { "d" };
    const size_t lens[1]  = { 1 };
    struct t_stat sts[4];

    struct Spoor *nc1 = spoor_clone(root);
    TEST_ASSERT(nc1 != NULL, "clone 1");
    struct Walkqid *w1 = dev9p.walk_attrs(root, nc1, names, lens, 1, sts);
    TEST_ASSERT(w1 != NULL && w1->spoor == nc1, "bind walk 1");
    walkqid_free(w1);
    spoor_clunk(nc1);   // parked
    TEST_EXPECT_EQ((u64)g_clunk_seen, 0ull, "parked, not clunked");

    larder_forget_all(&fx_client()->larder);
    u64 takes = fx_client()->dirfid.takes;
    TEST_EXPECT_EQ((u64)g_clunk_seen, 0ull, "the forget itself sends nothing");

    // The Larder is empty, so this one goes to the wire and fills it again. It
    // stays open, so nothing else parks.
    struct Spoor *nc2 = spoor_clone(root);
    TEST_ASSERT(nc2 != NULL, "clone 2");
    struct Walkqid *w2 = dev9p.walk_attrs(root, nc2, names, lens, 1, sts);
    TEST_ASSERT(w2 != NULL && w2->spoor == nc2, "bind walk 2");
    TEST_EXPECT_EQ((u64)g_wga_seen, 2ull, "walk 2 wired: the Larder was forgotten");
    walkqid_free(w2);

    // The Larder serves now, so this one reaches the take.
    struct Spoor *nc3 = spoor_clone(root);
    TEST_ASSERT(nc3 != NULL, "clone 3");
    struct Walkqid *w3 = dev9p.walk_attrs(root, nc3, names, lens, 1, sts);
    TEST_ASSERT(w3 != NULL && w3->spoor == nc3, "bind walk 3");
    TEST_EXPECT_EQ(fx_client()->dirfid.takes, takes, "the outdated fid was not taken");
    TEST_EXPECT_EQ((u64)g_clunk_seen, 1ull, "it was clunked");
    TEST_EXPECT_EQ((u64)g_wga_seen, 3ull, "and walk 3 wired instead");
    walkqid_free(w3);
    (void)p9_client_reader_pump_ready(fx_client());

    spoor_clunk(nc3);
    spoor_clunk(nc2);
    (void)p9_client_reader_pump_ready(fx_client());
    g_wga_type_ov = 0; g_wga_path_base = 0x20;
    teardown(root);
}

// G2 suspect backstop: a by-name op ERRORING through a consumed fid latches
// fid_suspect, and the close CLUNKS instead of re-parking -- the loop-breaker
// for a stale fid whose staleness event was unknowable (the evicted-dentry
// residual). Non-vacuous: without the suspect gate the close re-parks (no
// clunk) and the poisoned fid would serve again.
void test_dev9p_dirfid_suspect_not_reparked(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    g_wga_seen = 0; g_clunk_seen = 0;
    g_wga_type_ov = P9_QTDIR; g_wga_path_base = 0x20;

    const char  *names[1] = { "d" };
    const size_t lens[1]  = { 1 };
    struct t_stat sts[4];

    struct Spoor *nc1 = spoor_clone(root);
    TEST_ASSERT(nc1 != NULL, "clone 1");
    struct Walkqid *w1 = dev9p.walk_attrs(root, nc1, names, lens, 1, sts);
    TEST_ASSERT(w1 != NULL, "bind walk");
    walkqid_free(w1);

    g_unlinkat_fail_ecode = 2;   // ENOENT: the op through this fid errors
    TEST_ASSERT(dev9p.unlink(nc1, "x", 0) != 0, "the by-name op errors");
    g_unlinkat_fail_ecode = 0;

    u32 pre = g_clunk_seen;
    spoor_clunk(nc1);   // suspect -> clunk, never park
    TEST_EXPECT_EQ((u64)g_clunk_seen, (u64)pre + 1ull,
                   "a suspect fid is clunked at close, not re-parked");
    (void)p9_client_reader_pump_ready(fx_client());

    g_wga_type_ov = 0;
    teardown(root);
}

// L1d: dev9p_create must invalidate the PARENT's cached dentries (own-write) so a
// stale NEGATIVE entry for the created name cannot serve ENOENT for the new file.
// The parent's si_cvers is no reliable dirent version (Stratum stamps the parent
// best-effort after the dirent is published -- src/fs/fs.c
// fs_stamp_parent_dir_locked), so own-write invalidation is the SOLE coherence
// mechanism (no parent-cvers gate). Non-vacuous: fails if the
// dev9p_create -> larder_dentry_invalidate_name hook is missing.
void test_dev9p_create_invalidates_negative_dentry(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *nc = spoor_clone(root);
    TEST_ASSERT(nc != NULL, "clone target");
    struct Walkqid *w = dev9p.walk(root, nc, NULL, 0);
    TEST_ASSERT(w != NULL, "clone-walk");
    walkqid_free(w);

    // dev9p_create captures parent_path = c->qid.path pre-transition; nc inherited
    // root's qid via the 0-element clone-walk, so this is the parent dir.
    u64 parent = nc->qid.path;
    larder_dentry_install(&fx_client()->larder, larder_gen_snapshot(&fx_client()->larder),
                          parent, "newfile", 7, 0, /*negative=*/true);
    const char *nm[] = { "newfile" };
    size_t      ln[] = { 7 };
    struct t_stat sts[2];
    int nres; bool miss;
    TEST_ASSERT(larder_walk_serve(&fx_client()->larder, parent, nm, ln, 1, sts, &nres, &miss, NULL) &&
                miss, "negative dentry serves the miss pre-create");

    struct Spoor *opened = dev9p.create(nc, "newfile", 1 /*OWRITE*/, 0644u, 1000u);
    TEST_ASSERT(opened == nc, "create returns the Spoor");
    TEST_ASSERT(!larder_walk_serve(&fx_client()->larder, parent, nm, ln, 1, sts, &nres, &miss, NULL),
                "create invalidates the stale NEGATIVE dentry (no ENOENT for the new file)");

    spoor_clunk(nc);
    teardown(root);
}

// dev9p.create directory path: perm & DMDIR -> Tmkdir, then walk+lopen the new
// dir so the returned Spoor is opened OREAD on it.
void test_dev9p_create_dir(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *nc = spoor_clone(root);
    TEST_ASSERT(nc != NULL, "clone target");

    struct Walkqid *w = dev9p.walk(root, nc, NULL, 0);   // clone-walk
    TEST_ASSERT(w != NULL, "clone-walk");
    walkqid_free(w);

    // 0x80000000 == DMDIR (SYS_WALK_CREATE_DMDIR); omode OREAD for a dir.
    struct Spoor *opened = dev9p.create(nc, "newdir", 0 /*OREAD*/,
                                         0x80000000u | 0755u, 1000u);
    TEST_ASSERT(opened == nc,             "create(dir) returns the Spoor");
    TEST_ASSERT((nc->flag & COPEN) != 0,  "COPEN set after Tmkdir+walk+lopen");

    spoor_clunk(nc);
    teardown(root);
}

// A Proc near its share of fids (ARCH 21.12 part 5), on a thread of a fresh Proc,
// which is not exempt as this one's is. `leave` slots of the share are left free.
static struct test_dying g_share_thread;
static struct share_leg {
    struct Spoor *root;
    u32           leave;
    bool          ran;       // the leg reached its call, at the count it asked for
    bool          ok;
    s64           err;
    s32           grew;      // the caller's charged fids after the call, less before it
} g_share;

static u32 share_fill(struct FidPayer *fp, u32 leave) {
    u32 n = 0;
    while (__atomic_load_n(&fp->count, __ATOMIC_RELAXED) < PROC_FID_SHARE - leave &&
           fid_payer_charge(fp, true) == 0) n++;
    return n;
}

static void share_run(void (*fn)(void *arg), u32 leave, struct Spoor *root) {
    g_share = (struct share_leg){ .root = root, .leave = leave };
    if (!test_dying_start(&g_share_thread, fn, NULL, /*dead_now=*/false)) return;
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_share_thread));
    if (!test_dying_done(&g_share_thread)) { g_share.ran = false; return; }
    test_dying_reap(&g_share_thread);
}

static void share_mkdir(void *arg) {
    (void)arg;
    struct FidPayer *fp = proc_fid_payer(current_thread()->proc);
    struct Spoor *nc = fp ? spoor_clone(g_share.root) : NULL;
    if (!nc) return;
    struct Walkqid *w = dev9p.walk(g_share.root, nc, NULL, 0);
    if (!w) { nc->aux = NULL; spoor_unref(nc); return; }
    walkqid_free(w);
    u32 n = share_fill(fp, g_share.leave);
    u32 c0 = __atomic_load_n(&fp->count, __ATOMIC_RELAXED);
    g_share.ran = c0 == PROC_FID_SHARE - g_share.leave;
    g_share.ok  = dev9p.create(nc, "newdir", 0 /*OREAD*/, 0x80000000u | 0755u, 1000u) == nc;
    g_share.err = g_share.ok ? 0 : dev9p_create_errno(nc);
    g_share.grew = (s32)(__atomic_load_n(&fp->count, __ATOMIC_RELAXED) - c0);
    for (u32 i = 0; i < n; i++) fid_payer_uncharge(fp, true);
    spoor_clunk(nc);
}

// mkdir needs a second fid, for the new directory, and at the caller's share it is
// refused before the directory is made: a caller told EMFILE may close a file and
// retry, and must not then be told EEXIST. The control has one slot free, which is
// the directory's before the Tmkdir goes out: another thread cannot take it while
// the server makes the directory.
void test_dev9p_create_dir_at_the_share_makes_nothing(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    g_mkdir_seen = 0;
    share_run(share_mkdir, 1, root);
    struct share_leg roomy = g_share;
    u32 made = g_mkdir_seen, fids = g_mkdir_fids;
    share_run(share_mkdir, 0, root);
    struct share_leg full = g_share;
    u32 made2 = g_mkdir_seen;
    bool live = !fx_client()->dead;
    if (!g_share_thread.proc) teardown(root);

    TEST_ASSERT(roomy.ran && full.ran, "both callers ran, one slot below their share and at it");
    TEST_ASSERT(roomy.ok, "control: with one slot free the directory is made and opened");
    TEST_EXPECT_EQ((u64)made, 1ull, "control: by one Tmkdir");
    TEST_EXPECT_EQ((u64)fids, (u64)PROC_FID_SHARE, "with the last slot of its share taken before it went out");
    TEST_ASSERT(!full.ok, "at the share it is refused");
    TEST_EXPECT_EQ((u64)full.err, (u64)(s64)-T_E_MFILE, "EMFILE, the caller's own limit");
    TEST_EXPECT_EQ((u64)made2, (u64)made, "and no Tmkdir was sent");
    TEST_ASSERT(live, "the session lives");
}

// A mkdir the server refuses gives back the slot it held for the new directory, and
// its charge: a name that exists is the everyday case, and a slot lost to each would
// end as EMFILE for good. The control makes the directory.
void test_dev9p_create_dir_refused_gives_the_slot_back(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct p9_session *s = &fx_client()->session;
    g_mkdir_seen = 0;
    share_run(share_mkdir, 4, root);
    struct share_leg made = g_share;
    u64 held0 = (u64)p9_session_n_held_slots(s);
    g_mkdir_fail_ecode = 17;    // EEXIST
    share_run(share_mkdir, 4, root);
    g_mkdir_fail_ecode = 0;
    struct share_leg refused = g_share;
    u64 held1 = (u64)p9_session_n_held_slots(s);
    u32 seen = g_mkdir_seen;
    bool live = !fx_client()->dead;
    if (!g_share_thread.proc) teardown(root);

    TEST_ASSERT(made.ran && refused.ran, "both callers ran");
    TEST_EXPECT_EQ((u64)seen, 2ull, "each sent a Tmkdir");
    TEST_ASSERT(made.ok && held0 == 0, "control: the directory is made, and nothing is held after");
    TEST_ASSERT(!refused.ok, "the refused one");
    TEST_EXPECT_EQ((u64)refused.err, (u64)(s64)-T_E_EXIST, "says why");
    TEST_EXPECT_EQ(held1, 0ull, "and holds no slot");
    TEST_EXPECT_EQ((u64)(s64)refused.grew, 0ull, "nor a charge");
    TEST_ASSERT(live, "the session lives");
}

static void share_reissue(void *arg) {
    (void)arg;
    struct FidPayer *fp = proc_fid_payer(current_thread()->proc);
    struct Spoor *nc = fp ? spoor_clone(g_share.root) : NULL;
    if (!nc) return;
    const char  *names[1] = { "d" };
    const size_t lens[1]  = { 1 };
    struct t_stat sts[1];
    int why = 0;
    u32 n = share_fill(fp, g_share.leave);
    g_share.ran = __atomic_load_n(&fp->count, __ATOMIC_RELAXED) == PROC_FID_SHARE - g_share.leave;
    struct Walkqid *w = dev_walk_attrs(g_share.root, nc, names, lens, 1, sts, &why);
    g_share.ok  = w && w->spoor == nc;
    g_share.err = why;
    // The re-issued fid is one more slot of this Proc's share.
    if (g_share.ok) g_share.ran = g_share.ran && fid_payer_at_share(fp, true);
    if (w) walkqid_free(w);
    if (g_share.ok) spoor_clunk(nc);
    else            { nc->aux = NULL; spoor_unref(nc); }
    for (u32 i = 0; i < n; i++) fid_payer_uncharge(fp, true);
}

// A directory's parked fid is re-issued to a walker with room in its share, with
// nothing on the wire, and charged to it. At its share the walker is refused
// EMFILE as its own walk would be, and the parked fid, taken for it, is clunked.
void test_dev9p_dirfid_reissue_at_the_share(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    g_wga_seen = 0; g_clunk_seen = 0;
    g_wga_type_ov = P9_QTDIR; g_wga_path_base = 0x20;
    const char  *names[1] = { "d" };
    const size_t lens[1]  = { 1 };
    struct t_stat sts[1];
    struct Spoor *nc = spoor_clone(root);
    struct Walkqid *w = nc ? dev9p.walk_attrs(root, nc, names, lens, 1, sts) : NULL;
    bool parked = w && w->spoor == nc;
    if (w) walkqid_free(w);
    if (parked) spoor_clunk(nc);                       // parks the fid
    else if (nc) { nc->aux = NULL; spoor_unref(nc); }
    u32 wga0 = g_wga_seen, cl0 = g_clunk_seen;

    share_run(share_reissue, 1, root);
    struct share_leg roomy = g_share;
    u32 wga1 = g_wga_seen, cl1 = g_clunk_seen;
    u64 kept = (u64)p9_session_n_parked_fids(&fx_client()->session);
    share_run(share_reissue, 0, root);
    struct share_leg full = g_share;
    u32 wga2 = g_wga_seen, cl2 = g_clunk_seen;
    u64 left = (u64)p9_session_n_parked_fids(&fx_client()->session);
    bool live = !fx_client()->dead;
    g_wga_type_ov = 0; g_wga_path_base = 0x20;
    if (!g_share_thread.proc) teardown(root);

    TEST_ASSERT(parked && wga0 == 1u && cl0 == 0u, "premise: one walk on the wire, its fid parked");
    TEST_ASSERT(roomy.ran && full.ran, "both walkers ran, one slot below their share and at it");
    TEST_ASSERT(roomy.ok, "control: with one slot free the parked fid is re-issued");
    TEST_EXPECT_EQ((u64)wga1, (u64)wga0, "control: with nothing on the wire");
    TEST_EXPECT_EQ((u64)cl1, 0ull, "control: and its close parks it again");
    TEST_EXPECT_EQ(kept, 1ull, "control: one fid parked");
    TEST_ASSERT(!full.ok, "at the share the walk is refused");
    TEST_EXPECT_EQ((u64)full.err, (u64)T_E_MFILE, "EMFILE, the walker's own limit");
    TEST_EXPECT_EQ((u64)wga2, (u64)wga0, "its own walk is refused before the wire too");
    TEST_EXPECT_EQ((u64)cl2, 1ull, "the fid taken for it is clunked");
    TEST_EXPECT_EQ(left, 0ull, "and no longer parked");
    TEST_ASSERT(live, "the session lives");
}

// A lookup by name through a mounted 9P tree, on the caller's Territory.
static struct share_mount {
    struct Spoor *src, *at;      // the tree, and the directory it is mounted on
    const char   *path;
    u64           len;
    bool          open;          // STALK_OPEN; else a stat
    struct t_stat st;
} g_share_mount;

static void share_through_mount(void *arg) {
    (void)arg;
    struct share_mount *m = &g_share_mount;
    struct Proc *p = current_thread()->proc;
    struct FidPayer *fp = proc_fid_payer(p);
    p->caps      = CAP_DAC_OVERRIDE;     // the fake's modes let nobody search
    p->territory = territory_alloc();
    if (!fp || !p->territory || mount(p->territory, m->src, m->at, 0) != 0) return;
    u32 n = share_fill(fp, g_share.leave);
    g_share.ran = __atomic_load_n(&fp->count, __ATOMIC_RELAXED) == PROC_FID_SHARE - g_share.leave;
    int e = 0;
    if (m->open) {
        struct Spoor *q = stalk_err(p, g_share.root, m->path, m->len, STALK_OPEN, 0, &e);
        g_share.ok = q != NULL;
        if (q) spoor_clunk(q);
    } else {
        g_share.ok = stalk_stat(p, g_share.root, m->path, m->len, 0, &m->st, &e) == 0;
    }
    g_share.err = e;
    for (u32 i = 0; i < n; i++) fid_payer_uncharge(fp, true);
}

static struct share_leg share_mount_leg(const char *path, u64 len, bool open, u32 leave,
                                        struct Spoor *root) {
    g_share_mount.path = path;
    g_share_mount.len  = len;
    g_share_mount.open = open;
    g_share_mount.st   = (struct t_stat){ 0 };
    share_run(share_through_mount, leave, root);
    return g_share;
}

static struct Spoor *share_bind(struct Spoor *root, const char **names, int n) {
    const size_t lens[2] = { 1, 1 };
    struct t_stat sts[2];
    struct Spoor *nc = spoor_clone(root);
    struct Walkqid *w = nc ? dev9p.walk_attrs(root, nc, names, lens, n, sts) : NULL;
    bool bound = w && w->spoor == nc;
    if (w) walkqid_free(w);
    if (nc && !bound) { nc->aux = NULL; spoor_unref(nc); }
    return bound ? nc : NULL;
}

// A lookup through a mount binds nothing on the way (spoor_lend), so a Proc at its share
// can still ask about what lies below one, and about the mounted root itself. An open needs
// a fid, and no more than that one: with a single slot left it goes through the mount, and
// at the share it is refused EMFILE.
void test_dev9p_lookup_through_a_mount_at_the_share(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    const char *tree[1] = { "s" }, *at[2] = { "c", "d" };
    g_wga_type_ov = P9_QTDIR;
    g_wga_path_base = 0x40;                      // s: 0x40, apart from c, d and what is below
    struct Spoor *src = share_bind(root, tree, 1);
    g_wga_path_base = 0x20;                      // c: 0x20, d: 0x21; x is 0x22 below d, 0x20 below s
    struct Spoor *mp  = share_bind(root, at, 2);
    g_share_mount = (struct share_mount){ .src = src, .at = mp };
    struct share_leg below = { 0 }, itself = { 0 }, last = { 0 }, full = { 0 };
    struct t_stat st = { 0 };
    u32 wga = 0, zero = 0, clunks = 0, nofid = 0;
    if (src && mp) {
        g_wga_seen = g_clunk_seen = g_twalk_clone_seen = g_wga_newfid_n = 0;
        below  = share_mount_leg("c/d/x", 5, false, 0, root);
        st     = g_share_mount.st;
        wga    = g_wga_seen;
        for (u32 i = 0; i < g_wga_newfid_n; i++) nofid += g_wga_newfids[i] == P9_NOFID;
        itself = share_mount_leg("c/d", 3, false, 0, root);
        zero   = g_twalk_clone_seen;
        clunks = g_clunk_seen;
        last   = share_mount_leg("c/d/x", 5, true, 1, root);
        full   = share_mount_leg("c/d/x", 5, true, 0, root);
    }
    bool live = !fx_client()->dead, bound = src && mp;
    g_wga_type_ov = 0;
    g_share_mount = (struct share_mount){ 0 };
    if (src) spoor_clunk(src);
    if (mp) spoor_clunk(mp);
    if (!g_share_thread.proc) teardown(root);

    TEST_ASSERT(bound, "premise: s, and c/d to mount it on");
    TEST_ASSERT(below.ran && itself.ran && last.ran && full.ran, "every caller ran at the count it asked for");
    TEST_EXPECT_EQ((u64)below.err, 0ull, "at its share a Proc is not refused a stat below the mount");
    TEST_ASSERT(below.ok, "which succeeds");
    TEST_EXPECT_EQ(st.qid_path, 0x20ull, "and finds the mounted tree's file, not the covered one's");
    TEST_EXPECT_EQ((u64)wga, 2ull, "with one question on each side of the mount");
    TEST_EXPECT_EQ((u64)nofid, 2ull, "neither binding a fid");
    TEST_ASSERT(itself.ok, "nor is it refused a stat of the mounted root");
    TEST_EXPECT_EQ((u64)zero, 0ull, "no fid was cloned for either");
    TEST_EXPECT_EQ((u64)clunks, 0ull, "or let go");
    TEST_EXPECT_EQ((u64)last.err, 0ull, "one free slot is enough for an open through the mount");
    TEST_ASSERT(last.ok, "which succeeds");
    TEST_ASSERT(!full.ok, "control: with none it is refused");
    TEST_EXPECT_EQ((u64)full.err, (u64)T_E_MFILE, "EMFILE, the caller's own limit");
    TEST_ASSERT(live, "the session lives");
}

// What the Larder holds of a tree outlives its server, and is not the server's word. A
// lookup through a mount of a server that has gone fails, as the clone of the mount's source
// does (dev9p_lends). It goes here as one that is killed does, with nothing on the wire to tell
// the client: the first lookup has to find out, and the second meets a session that is dead.
// While the server is there the cache may answer the same two alone.
void test_dev9p_lookup_through_a_mount_of_a_dead_session(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    const char *tree[1] = { "s" }, *at[2] = { "c", "d" };
    const char *ask[2] = { ".", "x" };           // from the mount point: the mounted root, and below it
    g_wga_type_ov = P9_QTDIR;
    g_wga_path_base = 0x40;                      // s: 0x40
    struct Spoor *src = share_bind(root, tree, 1);
    g_wga_path_base = 0x20;                      // c: 0x20, d: 0x21
    struct Spoor *mp  = share_bind(root, at, 2);
    g_wga_path_base = 0x60;                      // x: 0x60
    struct Proc *p = proc_alloc();
    if (p) {
        p->caps      = CAP_DAC_OVERRIDE;         // the fake's modes let nobody search
        p->territory = territory_alloc();
    }
    bool mounted = src && mp && p && p->territory && mount(p->territory, src, mp, 0) == 0;
    int rc[3][2] = { { 0 } }, err[3][2] = { { 0 } };
    u64 found[2] = { 0 };
    u32 asked = 0;
    bool unaware = false;
    for (int round = 0; mounted && round < 3; round++) {     // the server's answer, the cache's, none
        u32 before = g_wga_seen + g_tgetattr_seen + g_twalk_clone_seen;
        if (round == 2) {
            g_loopback.closed = true;
            unaware = !fx_client()->dead;
        }
        for (int i = 0; i < 2; i++) {
            struct t_stat st = { 0 };
            rc[round][i] = stalk_stat(p, mp, ask[i], 1, 0, &st, &err[round][i]);
            if (round == 1) found[i] = st.qid_path;
        }
        if (round == 1) asked = g_wga_seen + g_tgetattr_seen + g_twalk_clone_seen - before;
    }
    g_wga_type_ov = 0;
    g_wga_path_base = 0x20;
    bool found_out = fx_client()->dead;
    if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); }
    if (src) spoor_clunk(src);
    if (mp) spoor_clunk(mp);
    teardown(root);

    TEST_ASSERT(mounted, "premise: s, mounted on c/d");
    TEST_ASSERT(unaware, "premise: the server goes and nobody has told the client");
    for (int i = 0; i < 2; i++) {
        TEST_EXPECT_EQ((u64)(s64)rc[0][i], 0ull, "control: a live session answers");
        TEST_EXPECT_EQ((u64)(s64)rc[1][i], 0ull, "control: and answers again");
    }
    TEST_EXPECT_EQ(found[0], 0x40ull, "control: '.' is the mounted root");
    TEST_EXPECT_EQ(found[1], 0x60ull, "control: x is the mounted tree's");
    TEST_EXPECT_EQ((u64)asked, 0ull, "control: from the cache alone the second time");
    TEST_EXPECT_EQ((u64)(s64)rc[2][0], (u64)-1ll, "the mounted root of a server that has gone is not answered from the cache");
    TEST_EXPECT_EQ((u64)err[2][0], (u64)T_E_IO, "it is EIO");
    TEST_EXPECT_EQ((u64)(s64)rc[2][1], (u64)-1ll, "nor is a name below it");
    TEST_EXPECT_EQ((u64)err[2][1], (u64)T_E_IO, "EIO again, not an answer about the name");
    TEST_ASSERT(found_out, "and the session knows that it is dead");
}

// dev9p.fsync routes through p9_client_fsync -> Tsync; the responder Rfsync
// makes it return 0 (durability barrier; FS-mutation foundation).
void test_dev9p_fsync(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    TEST_ASSERT(dev9p.fsync != NULL, "dev9p has .fsync slot");
    TEST_EXPECT_EQ((u64)dev9p.fsync(root, 0), (u64)0, "fsync(full) -> 0");
    TEST_EXPECT_EQ((u64)dev9p.fsync(root, 1), (u64)0, "fsync(datasync) -> 0");
    teardown(root);
}

// dev9p.readdir routes through p9_client_readdir -> Treaddir; the responder
// returns one 27-byte dirent ("foo"). Verifies the raw 9P2000.L dirent stream
// reaches the caller (the SYS_READDIR handler does the cookie-advance parse).
void test_dev9p_readdir(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    TEST_ASSERT(dev9p.readdir != NULL, "dev9p has .readdir slot");

    u8 buf[128];
    long got = dev9p.readdir(root, buf, (long)sizeof(buf), 0);
    TEST_EXPECT_EQ((u64)got, (u64)27, "readdir returned the 27-byte dirent run");
    // Layout: qid(13) + offset(8) + dtype(1) + name_len(2 LE @22) + name(@24).
    TEST_EXPECT_EQ((u64)buf[22], (u64)3, "dirent name_len == 3");
    TEST_ASSERT(buf[24] == 'f' && buf[25] == 'o' && buf[26] == 'o',
                "dirent name is 'foo'");
    teardown(root);
}

// #955 regression: the Treaddir `offset` is an OPAQUE resume cookie. Stratum's
// cookies for real dirents are hash-derived u64 values that routinely exceed
// INT64_MAX (bit 63 set); the kernel carries the cookie through the s64
// Spoor.offset, so dev9p_readdir MUST reinterpret the bits straight back to u64
// rather than sign-clamping a "negative" value to 0. Pre-fix, the clamp restarted
// enumeration at 0 -> a paginating reader re-fetched the first batch forever.
void test_dev9p_readdir_cookie_high_bit(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");

    u8 buf[128];
    // A cookie with bit 63 set: as an s64 this is negative; the pre-fix clamp
    // would forward 0 on the wire instead.
    s64 hi_cookie = (s64)0xC123456789ABCDEFULL;
    g_readdir_req_offset = 0xdeadbeefu;   // sentinel; the responder overwrites it
    long got = dev9p.readdir(root, buf, (long)sizeof(buf), hi_cookie);
    TEST_EXPECT_EQ((u64)got, (u64)27, "readdir still returns the dirent run");
    TEST_EXPECT_EQ(g_readdir_req_offset, 0xC123456789ABCDEFULL,
                   "dev9p_readdir forwards the high-bit cookie verbatim (no sign-clamp)");
    teardown(root);
}

// A dirent name is one path component. A server that sends an empty one, or
// one holding a '/' or a NUL, would steer a walker that joins it to the path it
// lists (rm -r, cp -r, mv across devices) out of that tree, so the syscall's
// readdir run refuses it as malformed (EIO), as Linux's verify_dirent_name
// does. The controls are the same reply naming "foo" and "..".
void test_dev9p_readdir_refuses_bad_names(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    static const u8 slash[] = {'x','/','.','.'};
    static const u8 nul[]   = {'a','\0','b'};
    static const u8 dots[]  = {'.','.'};
    u8 buf[128];
    u64 cookie = 0;
    s64 foo = spoor_readdir_run(root, buf, (long)sizeof(buf), &cookie);
    g_rd_name = dots;  g_rd_name_len = sizeof(dots);
    s64 dd = spoor_readdir_run(root, buf, (long)sizeof(buf), &cookie);
    g_rd_name = slash; g_rd_name_len = sizeof(slash);
    s64 sl = spoor_readdir_run(root, buf, (long)sizeof(buf), &cookie);
    g_rd_name = nul;   g_rd_name_len = sizeof(nul);
    s64 nu = spoor_readdir_run(root, buf, (long)sizeof(buf), &cookie);
    g_rd_name = slash; g_rd_name_len = 0;
    s64 em = spoor_readdir_run(root, buf, (long)sizeof(buf), &cookie);
    g_rd_name = g_rd_foo;            // fixture hygiene, before any assert
    g_rd_name_len = sizeof(g_rd_foo);
    teardown(root);

    TEST_EXPECT_EQ((u64)foo, (u64)27, "the control \"foo\": the run is delivered");
    TEST_EXPECT_EQ((u64)dd, (u64)26, "the control \"..\": the run is delivered");
    TEST_EXPECT_EQ((u64)sl, (u64)(s64)(-T_E_IO), "a name holding '/' -> EIO");
    TEST_EXPECT_EQ((u64)nu, (u64)(s64)(-T_E_IO), "a name holding a NUL -> EIO");
    TEST_EXPECT_EQ((u64)em, (u64)(s64)(-T_E_IO), "an empty name -> EIO");
}

// dev9p.rename routes through p9_client_renameat -> Trenameat; the responder
// Rrenameat makes it return 0. olddir == newdir == root exercises the same-Dev
// same-session path (the common case -- corvus's identity.db tmp->real swap).
void test_dev9p_rename(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    TEST_ASSERT(dev9p.rename != NULL, "dev9p has .rename slot");
    TEST_EXPECT_EQ((u64)dev9p.rename(root, "old", root, "new"), (u64)0,
                    "rename(old -> new) within one dir -> 0");
    teardown(root);
}

// A second dev9p session over the same responder: two p9_clients, two servers.
static void *fx_client_b_slot;
static struct p9_client *fx_client_b(void) {
    return test_fixture(&fx_client_b_slot, sizeof(struct p9_client));
}

static struct p9_loopback g_loopback_b;
static u8 *fx_recv_buf_b(void) {
    static void *slot;
    return test_fixture(&slot, DEV9P_FRAME);
}
static u8 *fx_loopback_resp_b(void) {
    static void *slot;
    return test_fixture(&slot, DEV9P_FRAME);
}

static struct Spoor *open_session_b(void) {
    // A red test returned before its close: its session is still up.
    if (fx_client_b()->magic == P9_CLIENT_MAGIC) p9_client_destroy(fx_client_b());
    if (g_loopback_b.magic == P9_LOOPBACK_MAGIC) p9_loopback_destroy(&g_loopback_b);
    if (p9_loopback_init(&g_loopback_b, fx_loopback_resp_b(), DEV9P_FRAME,
                         dev9p_responder, NULL) != 0) return NULL;
    if (p9_client_init(fx_client_b(), /*root_fid=*/0, 8192, p9_loopback_ops_for(&g_loopback_b),
                       fx_recv_buf_b(), DEV9P_FRAME) != 0) return NULL;
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    if (p9_client_handshake(fx_client_b(), uname, sizeof(uname), aname, sizeof(aname), 0) != 0)
        return NULL;
    return dev9p_attach_client(fx_client_b(), /*root_fid=*/0);
}

static void close_session_b(struct Spoor *other) {
    spoor_clunk(other);
    p9_client_destroy(fx_client_b());
    p9_loopback_destroy(&g_loopback_b);
}

// Two dev9p mounts are two p9_clients, two servers, and a 9P renameat names two
// fids of ONE session: the slot answers a rename between them EXDEV (vote M15)
// before the wire. The Rlerror armed for the next Trenameat is the witness --
// either server would answer a rename that reached it with that -- and the
// control, a rename within the first session, does reach it.
void test_dev9p_rename_two_sessions(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "the first session's root");
    struct Spoor *other = open_session_b();
    TEST_ASSERT(other != NULL, "the second session's root");
    TEST_ASSERT(other->dev == root->dev && other->devno != root->devno,
                "one Dev, two instances");

    g_renameat_fail_ecode = 39;
    s64 a_to_b = dev9p.rename(root, "old", other, "new");
    s64 b_to_a = dev9p.rename(other, "old", root, "new");
    u32 armed = g_renameat_fail_ecode;
    s64 a_to_a = dev9p.rename(root, "old", root, "new");
    g_renameat_fail_ecode = 0;       // fixture hygiene, before any assert
    close_session_b(other);
    teardown(root);

    TEST_EXPECT_EQ((u64)a_to_b, (u64)(s64)(-T_E_XDEV),
                   "a rename from one session's directory into another's -> EXDEV");
    TEST_EXPECT_EQ((u64)b_to_a, (u64)(s64)(-T_E_XDEV), "and the other way -> EXDEV");
    TEST_EXPECT_EQ((u64)armed, (u64)39, "no Trenameat reached either server");
    TEST_EXPECT_EQ((u64)a_to_a, (u64)(s64)(-39),
                   "the control: a rename within one session reaches its server");
}

// The syscall's rename mechanics (SYS_RENAME and the phenotype renameat share
// them) answer two devices EXDEV -- two Devs, or two sessions of dev9p -- before
// they ask either Dev anything: before ramfs's missing rename slot (OPNOTSUPP),
// before the permission check's stats, and before any wire op. The armed
// getattr failure is the stats' witness: a stat that ran would read EIO, as the
// control within one session shows.
void test_dev9p_rename_in_dirs_two_devs(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "a dev9p root");
    struct Spoor *other = open_session_b();
    TEST_ASSERT(other != NULL, "a second dev9p session's root");
    struct Spoor *rd = devramfs.attach("");
    TEST_ASSERT(rd != NULL, "the ramfs root");
    TEST_ASSERT(devramfs.rename == NULL, "devramfs has no rename slot");
    struct Proc *p = current_thread()->proc;

    larder_attr_invalidate(&fx_client()->larder, root->qid.path);
    larder_attr_invalidate(&fx_client_b()->larder, other->qid.path);
    g_ga_fail_ecode = 2;
    g_renameat_fail_ecode = 39;
    s64 rd_to_9p = spoor_rename_in_dirs(p, rd, root, "a", "b");
    s64 p9_to_rd = spoor_rename_in_dirs(p, root, rd, "a", "b");
    s64 a_to_b   = spoor_rename_in_dirs(p, root, other, "a", "b");
    s64 b_to_a   = spoor_rename_in_dirs(p, other, root, "a", "b");
    u32 armed    = g_renameat_fail_ecode;
    s64 rd_to_rd = spoor_rename_in_dirs(p, rd, rd, "a", "b");
    s64 a_to_a   = spoor_rename_in_dirs(p, root, root, "a", "b");
    g_ga_fail_ecode = 0;             // fixture hygiene, before any assert
    g_renameat_fail_ecode = 0;
    spoor_clunk(rd);
    close_session_b(other);
    teardown(root);

    TEST_EXPECT_EQ((u64)rd_to_9p, (u64)(s64)(-T_E_XDEV),
                   "ramfs -> dev9p: EXDEV, before ramfs's missing slot");
    TEST_EXPECT_EQ((u64)p9_to_rd, (u64)(s64)(-T_E_XDEV), "dev9p -> ramfs: EXDEV, before any Dev op");
    TEST_EXPECT_EQ((u64)a_to_b, (u64)(s64)(-T_E_XDEV),
                   "one dev9p session -> another: EXDEV, before the permission stats");
    TEST_EXPECT_EQ((u64)b_to_a, (u64)(s64)(-T_E_XDEV), "and the other way");
    TEST_EXPECT_EQ((u64)armed, (u64)39, "no Trenameat reached a server");
    TEST_EXPECT_EQ((u64)rd_to_rd, (u64)(s64)(-T_E_OPNOTSUPP),
                   "the control within ramfs: the missing slot -> OPNOTSUPP");
    TEST_EXPECT_EQ((u64)a_to_a, (u64)(s64)(-T_E_IO),
                   "the control within one session: the permission stat ran, and its armed failure reads EIO");
}

// dev9p.unlink routes through p9_client_unlinkat -> Tunlinkat; the responder
// Runlinkat makes it return 0. Both the file (flags 0) and the rmdir
// (P9_UNLINK_AT_REMOVEDIR) flag values reach the wire intact.
void test_dev9p_unlink(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    TEST_ASSERT(dev9p.unlink != NULL, "dev9p has .unlink slot");
    TEST_EXPECT_EQ((u64)dev9p.unlink(root, "victim", 0u), (u64)0,
                    "unlink(file) -> 0");
    TEST_EXPECT_EQ((u64)dev9p.unlink(root, "emptydir", P9_UNLINK_AT_REMOVEDIR),
                    (u64)0, "unlink(REMOVEDIR) -> 0");
    teardown(root);
}

// #80 regression (the unlink/rename errno-loss): a Tunlinkat / Trenameat the
// server rejects must surface the REAL errno, not a flat -1. Pre-fix BOTH slots
// did `if (rc != 0) return -1`, and both handlers did `return rc == 0 ? 0 : -1`
// -- so EISDIR (unlink a directory), ENOTEMPTY (rmdir a populated one), and a
// genuine EACCES all arrived as the same indistinguishable value, which the
// pouch boundary-line renders EIO and libthyla-rs maps to Error::Io. That is
// what forced musl's remove() onto the lstat-dispatch workaround (patch 0027):
// its classic form branches on the unlink-a-directory errno, which never
// arrived.
//
// Unlike the create path (#99), no side-channel was needed -- these slots
// already return `int`. The bug was purely that the value was thrown away.
//
// Non-vacuous: restore either `return -1` and the corresponding assertion fails.
void test_dev9p_unlink_rename_errno_propagates(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");

    // ENOTEMPTY -- rmdir on a populated directory: a server errno crosses the
    // syscall boundary BY VALUE, named here or not. This is exactly the case that
    // must reach userspace intact.
    g_unlinkat_fail_ecode = T_E_NOTEMPTY;
    TEST_EXPECT_EQ((u64)(s64)dev9p.unlink(root, "populated", P9_UNLINK_AT_REMOVEDIR),
                   (u64)(s64)(-39),
                   "rmdir(non-empty) surfaces the server's -ENOTEMPTY, not -1");

    // EISDIR (21) -- unlink without REMOVEDIR on a directory. The errno musl's
    // classic remove() switches on.
    g_unlinkat_fail_ecode = 21;
    TEST_EXPECT_EQ((u64)(s64)dev9p.unlink(root, "adir", 0u), (u64)(s64)(-21),
                   "unlink(directory) surfaces the server's -EISDIR, not -1");

    // EPERM (1) is the ONE value that cannot cross intact: -1 collides with the
    // flat generic-failure sentinel (errno.h's T_E_PERM warning), so
    // dev9p_wire_errno folds it onto EACCES -- the registry's sanctioned
    // permission-denied code. Losing EPERM-vs-EACCES is a far smaller lie than
    // reporting a permission problem as an I/O error.
    g_unlinkat_fail_ecode = 1;
    TEST_EXPECT_EQ((u64)(s64)dev9p.unlink(root, "denied", 0u), (u64)(s64)(-T_E_ACCES),
                   "a server EPERM folds onto EACCES (never the flat -1)");

    // The rename slot carries the identical contract.
    g_renameat_fail_ecode = 39;
    TEST_EXPECT_EQ((u64)(s64)dev9p.rename(root, "old", root, "populated"),
                   (u64)(s64)(-39),
                   "rename onto a non-empty dir surfaces -ENOTEMPTY, not -1");

    // A local argument reject is EINVAL, distinguishable from every wire
    // verdict above (an empty name never reaches the server at all).
    TEST_EXPECT_EQ((u64)(s64)dev9p.unlink(root, "", 0u), (u64)(s64)(-T_E_INVAL),
                   "an empty name is rejected locally as EINVAL");

    g_unlinkat_fail_ecode = 0;
    g_renameat_fail_ecode = 0;
    teardown(root);
}

// A-2a: dev9p_stat_native maps the server's Rgetattr (mode/uid/gid/size)
// into struct t_stat -- the metadata source SYS_FSTAT + the kernel rwx layer
// (A-2d) read for a Stratum-backed file.
void test_dev9p_stat_native_maps_getattr(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    TEST_ASSERT(dev9p.stat_native != NULL, "dev9p has .stat_native slot");
    struct t_stat st;
    TEST_EXPECT_EQ((u64)dev9p.stat_native(root, &st), (u64)0,
                    "stat_native -> 0 (Rgetattr)");
    TEST_EXPECT_EQ((u64)st.uid, (u64)0x1234u, "uid from Rgetattr");
    TEST_EXPECT_EQ((u64)st.gid, (u64)0x5678u, "gid from Rgetattr");
    TEST_EXPECT_EQ((u64)st.mode, (u64)0100644u, "mode from Rgetattr");
    TEST_EXPECT_EQ((u64)st.size, (u64)0x100u, "size from Rgetattr");
    teardown(root);
}

// A-2a: dev9p_wstat_native maps the T_WSTAT_* mask + (mode, uid, gid) onto a
// Tsetattr that reaches the wire intact -- the chmod/chown write path. Proves
// the T_WSTAT_* == P9_SETATTR_* no-translation map.
void test_dev9p_wstat_native_drives_setattr(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    TEST_ASSERT(dev9p.wstat_native != NULL, "dev9p has .wstat_native slot");
    g_setattr_valid = g_setattr_mode = g_setattr_uid = g_setattr_gid = 0xdeadbeefu;
    TEST_EXPECT_EQ((u64)dev9p.wstat_native(root,
                       T_WSTAT_MODE | T_WSTAT_UID | T_WSTAT_GID,
                       0640u, 1000u, 2000u, 0, NULL), (u64)0,
                    "wstat_native -> 0 (Rsetattr)");
    TEST_EXPECT_EQ((u64)g_setattr_valid,
                    (u64)(T_WSTAT_MODE | T_WSTAT_UID | T_WSTAT_GID),
                    "valid mask reached the wire");
    TEST_EXPECT_EQ((u64)g_setattr_mode, (u64)0640u, "mode on the wire");
    TEST_EXPECT_EQ((u64)g_setattr_uid, (u64)1000u, "uid on the wire");
    TEST_EXPECT_EQ((u64)g_setattr_gid, (u64)2000u, "gid on the wire");
    teardown(root);
}

// A-3b: a synthetic Proc carrying only the identity perm_check reads.
static void mkproc9(struct Proc *p, u32 principal, u32 pgid) {
    for (size_t i = 0; i < sizeof(*p); i++) ((u8 *)p)[i] = 0;
    p->principal_id   = principal;
    p->primary_gid    = pgid;
    p->supp_gid_count = 0;
    p->caps           = CAP_NONE;
}

// A-3b: dev9p enforcement composes dev9p_stat_native (the loopback Rgetattr:
// uid 0x1234, gid 0x5678, mode 0100644 = -rw-r--r--) with perm_check. Proves the
// wiring on dev9p SPECIFICALLY (devramfs is the A-2d test) reads the right
// owner/group/other bits, and that PRINCIPAL_SYSTEM gets NO ambient bypass (I-22).
void test_dev9p_perm_enforced_deny_allow(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    TEST_ASSERT(dev9p.perm_enforced, "dev9p enforces rwx (A-3b)");
    struct t_stat st;
    TEST_EXPECT_EQ((u64)dev9p.stat_native(root, &st), (u64)0, "stat_native -> 0");

    struct Proc owner, grp, other, sys;
    mkproc9(&owner, 0x1234u, 0x9999u);              // owner == st.uid
    mkproc9(&grp,   0x4321u, 0x5678u);              // member of st.gid
    mkproc9(&other, 0x4321u, 0x9999u);              // neither owner nor group
    mkproc9(&sys,   PRINCIPAL_SYSTEM, GID_SYSTEM);  // system, but not owner/group

    TEST_EXPECT_EQ(perm_check(&owner, &st, PERM_W), 0,  "dev9p owner W allowed (rw-)");
    TEST_EXPECT_EQ(perm_check(&grp,   &st, PERM_R), 0,  "dev9p group R allowed (r--)");
    TEST_EXPECT_EQ(perm_check(&grp,   &st, PERM_W), -1, "dev9p group W denied");
    TEST_EXPECT_EQ(perm_check(&other, &st, PERM_R), 0,  "dev9p other R allowed (r--)");
    TEST_EXPECT_EQ(perm_check(&other, &st, PERM_W), -1, "dev9p other W denied");
    TEST_EXPECT_EQ(perm_check(&sys,   &st, PERM_W), -1,
                   "dev9p PRINCIPAL_SYSTEM W denied (I-22: no identity bypass)");
    teardown(root);
}

// =============================================================================
// Remote readiness (net-6b-2b; the #98 SAMPLE/ARM split): dev9p's QTPOLL files
// against a scripted readiness server on the multi-queue loopback, with the live
// poll-pump kthread as the reader -- the production path, end to end, short of
// netd itself (the boot probes cover netd and ptyfs).
// =============================================================================

static void *fx_np_client_slot;
static struct p9_client *fx_np_client(void) {
    return test_fixture(&fx_np_client_slot, sizeof(struct p9_client));
}

static struct p9_mq_loopback *fx_np_mq(void) {
    static void *slot;
    return test_fixture(&slot, sizeof(struct p9_mq_loopback));
}
static u8 *fx_np_recv_buf(void) {
    static void *slot;
    return test_fixture(&slot, DEV9P_FRAME);
}

// The scripted server. The file's readiness is `g_np_level`, or `g_np_rise_level`
// once it has answered `g_np_rise_after` snapshots (0 = never). A snapshot is answered at
// once unless the server is hung (`g_np_hung`); an arm is answered at once if the
// level already covers it, else held. `g_np_eagain_after_snap` != 0 refuses that
// many sends after every answered snapshot -- so the pass's arm meets a full ring.
// Every frame it sees takes the next `g_np_seq`, so a test can order two.
static volatile u16  g_np_level;
static volatile u16  g_np_rise_level;
static volatile u32  g_np_rise_after;
static volatile bool g_np_hung;
static volatile u32  g_np_eagain_after_snap;
static volatile u32  g_np_snaps, g_np_arms, g_np_flushes, g_np_clunks, g_np_bad_offsets;
static volatile u32  g_np_seq, g_np_arm_seq, g_np_flush_seq;
static volatile u16  g_np_snap_tag, g_np_arm_tag, g_np_flush_oldtag;
static volatile u32  g_np_ready_fid;
static volatile bool g_np_ready_clunked;

static u16 np_level_now(void) {
    u32 after = g_np_rise_after;
    if (after != 0 && g_np_snaps >= after) return g_np_rise_level;
    return g_np_level;
}

static int np_rread(u8 *resp, size_t cap, u16 tag, u16 revents) {
    size_t total = P9_HDR_LEN + 4 + 4;
    if (cap < total) return -1;
    resp[0] = (u8)total; resp[1] = 0; resp[2] = 0; resp[3] = 0;
    resp[4] = P9_RREAD;
    resp[5] = (u8)(tag & 0xff); resp[6] = (u8)(tag >> 8);
    resp[7] = 4; resp[8] = 0; resp[9] = 0; resp[10] = 0;
    resp[11] = (u8)(revents & 0xff); resp[12] = (u8)(revents >> 8);
    resp[13] = 0; resp[14] = 0;
    return (int)total;
}

int test_p9_header_reply(u8 *resp, size_t cap, u8 type, u16 tag) {
    if (cap < P9_HDR_LEN) return -1;
    resp[0] = 7; resp[1] = 0; resp[2] = 0; resp[3] = 0;
    resp[4] = type;
    resp[5] = (u8)(tag & 0xff); resp[6] = (u8)(tag >> 8);
    return (int)P9_HDR_LEN;
}

// Tversion / Tattach / Twalk for the fixture: every walked name is the
// readiness file (QTFILE | QTPOLL).
int test_p9_handshake_reply(const u8 *req, size_t req_len, u8 type, u16 tag,
                            u8 *resp, size_t resp_cap) {
    if (type == P9_TVERSION) {
        size_t total = P9_HDR_LEN + 4 + 2 + 8;
        if (resp_cap < total) return -1;
        resp[0] = (u8)total; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RVERSION;
        resp[5] = 0xff; resp[6] = 0xff;
        resp[7] = 0; resp[8] = 0x20; resp[9] = 0; resp[10] = 0;     // msize=8192
        resp[11] = 8; resp[12] = 0;
        const char *v = "9P2000.L";
        for (int i = 0; i < 8; i++) resp[13 + i] = (u8)v[i];
        return (int)total;
    }
    if (type == P9_TATTACH) {
        size_t total = P9_HDR_LEN + P9_QID_LEN;
        if (resp_cap < total) return -1;
        resp[0] = (u8)total; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RATTACH;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)(tag >> 8);
        resp[7] = P9_QTDIR;
        for (int i = 0; i < 4; i++) resp[8 + i] = 0;
        resp[12] = 1; for (int i = 1; i < 8; i++) resp[12 + i] = 0;
        return (int)total;
    }
    // P9_TWALK
    if (req_len < P9_HDR_LEN + 4 + 4 + 2) return -1;
    u16 nwname = (u16)req[15] | ((u16)req[16] << 8);
    size_t total = P9_HDR_LEN + 2 + (size_t)nwname * P9_QID_LEN;
    if (resp_cap < total) return -1;
    resp[0] = (u8)(total & 0xff); resp[1] = (u8)(total >> 8); resp[2] = 0; resp[3] = 0;
    resp[4] = P9_RWALK;
    resp[5] = (u8)(tag & 0xff); resp[6] = (u8)(tag >> 8);
    resp[7] = (u8)(nwname & 0xff); resp[8] = (u8)(nwname >> 8);
    for (u16 i = 0; i < nwname; i++) {
        size_t off = P9_HDR_LEN + 2 + (size_t)i * P9_QID_LEN;
        resp[off] = (u8)(P9_QTFILE | P9_QTPOLL);
        for (int j = 0; j < 4; j++) resp[off + 1 + j] = 0;
        resp[off + 5] = (u8)(0x10 + i);
        for (int j = 1; j < 8; j++) resp[off + 5 + j] = 0;
    }
    return (int)total;
}

// A server that is silent: it takes a Tflush and a Tclunk, and answers when np_speak lets it.
static bool g_np_silent;
static u32  g_np_owed_n;
static struct { u8 type; u16 tag; } g_np_owed[8];

static int np_end_reply(u8 *resp, size_t cap, u8 type, u16 tag) {
    if (!g_np_silent || g_np_owed_n == sizeof g_np_owed / sizeof g_np_owed[0])
        return test_p9_header_reply(resp, cap, type, tag);
    g_np_owed[g_np_owed_n].type = type;
    g_np_owed[g_np_owed_n].tag  = tag;
    g_np_owed_n++;
    return 0;
}

// Runs inside mq_send under the mq lock, so it may set the ring's eagain budget.
static int np_responder(void *ctx, const u8 *req, size_t req_len,
                        u8 *resp, size_t resp_cap) {
    (void)ctx;
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) < 0) return -1;
    g_np_seq++;
    if (type == P9_TVERSION || type == P9_TATTACH || type == P9_TWALK)
        return test_p9_handshake_reply(req, req_len, type, tag, resp, resp_cap);
    if (type == P9_TREAD) {
        if (req_len < P9_HDR_LEN + 4 + 8 + 4) return -1;
        g_np_ready_fid = le32_at(req + 7);
        u64 off = le64_at(req + 11);
        if ((off & ~(P9_POLL_MASK | P9_POLL_SNAPSHOT)) != P9_DATA_READY) g_np_bad_offsets++;
        u16 rv = (u16)(np_level_now() & ((off & P9_POLL_MASK) | POLLERR | POLLHUP));
        if (off & P9_POLL_SNAPSHOT) {
            g_np_snaps++;
            g_np_snap_tag = tag;
            if (g_np_hung) return 0;
            // A responder runs under mq->lock: the store is the locked one.
            if (g_np_eagain_after_snap) fx_np_mq()->eagain_budget = g_np_eagain_after_snap;
            return np_rread(resp, resp_cap, tag, rv);
        }
        g_np_arms++;
        g_np_arm_tag = tag;
        g_np_arm_seq = g_np_seq;
        return rv ? np_rread(resp, resp_cap, tag, rv) : 0;
    }
    if (type == P9_TFLUSH) {
        g_np_flushes++;
        g_np_flush_seq = g_np_seq;
        if (req_len >= P9_HDR_LEN + 2)
            g_np_flush_oldtag = (u16)(req[7] | ((u16)req[8] << 8));
        return np_end_reply(resp, resp_cap, P9_RFLUSH, tag);
    }
    if (type == P9_TCLUNK) {
        g_np_clunks++;
        if (req_len >= P9_HDR_LEN + 4 && le32_at(req + 7) == g_np_ready_fid)
            g_np_ready_clunked = true;
        return np_end_reply(resp, resp_cap, P9_RCLUNK, tag);
    }
    return -1;
}

// Hand the kthread a reply the server "sends" later: the answer to a held arm.
// The kthread reads only over a ready stream, so the append walks the mq's
// readiness hooks as mq_send's does.
static void mq_inject_rread(struct p9_mq_loopback *mq, u16 tag, u16 revents) {
    u8 frame[P9_HDR_LEN + 8];
    int n = np_rread(frame, sizeof(frame), tag, revents);
    spin_lock(&mq->lock);
    for (int i = 0; i < n; i++) mq->ring[mq->tail + (u32)i] = frame[i];
    mq->tail += (u32)n;
    spin_unlock(&mq->lock);
    poll_waiter_list_wake(&mq->ready_list);
}

static void np_inject_rread(u16 tag, u16 revents) {
    mq_inject_rread(fx_np_mq(), tag, revents);
}

static void np_speak(void) {
    struct p9_mq_loopback *mq = fx_np_mq();
    spin_lock(&mq->lock);
    g_np_silent = false;
    for (u32 i = 0; i < g_np_owed_n; i++) {
        u8 frame[P9_HDR_LEN];
        (void)test_p9_header_reply(frame, sizeof frame, g_np_owed[i].type, g_np_owed[i].tag);
        for (u32 b = 0; b < sizeof frame; b++) mq->ring[mq->tail + b] = frame[b];
        mq->tail += (u32)sizeof frame;
    }
    g_np_owed_n = 0;
    spin_unlock(&mq->lock);
    poll_waiter_list_wake(&mq->ready_list);
}

// The one message-queue fixture, and everything a test hangs on it, live in
// static storage rather than on the test's stack. A failing assert returns
// early, and what it leaves linked -- a hook on the file's list, a poller thread
// in the poll core, the client the kthread pumps -- has to stay whole until the
// runner's release (test_dev9p_np_release) takes it down: a hook on a dead stack
// frame would be written by the next arm's walk, and a client the next setup
// re-initialised would be pumped mid-rewrite.
#define NP_HOOKS 3
struct np_fixture {
    struct Spoor      *root;
    struct Spoor      *ready;     // the walked QTPOLL file (owned by `proc`'s handle once installed)
    bool               ready_loose;   // walked, not yet installed: the teardown's to clunk
    struct Proc       *proc;
    hidx_t             fd;
    u32                ops0;      // the arm registry's length before the test
    bool               mq_up;
    bool               client_up;
    struct Rendez      r[NP_HOOKS];
    struct poll_waiter pw[NP_HOOKS];   // hooks a test registers through dev9p_poll_arm
    struct Thread     *poller;    // a poller thread; the teardown joins it first
};
static struct np_fixture g_np;
static bool              g_np_live;

// The poller thread's side (test_dev9p_poll_arm_wakes_the_parked_poller).
static struct Proc  *g_np_poll_proc;
static hidx_t        g_np_poll_fd;
static volatile s64  g_np_poll_result;
static volatile s16  g_np_poll_revents;
static volatile u64  g_np_poll_took;
static volatile bool g_np_poll_exited;

// NULL when a failed test's fixture is still up: re-initialising the client the
// kthread may still pump would corrupt it, so the tests after one that could not
// be taken down fail here instead.
static struct np_fixture *np_setup(void) {
    if (g_np_live) return NULL;
    struct np_fixture *f = &g_np;
    *f = (struct np_fixture){0};
    g_np_live = true;               // from here the teardown owns what is set up
    g_np_level = 0; g_np_rise_level = 0; g_np_rise_after = 0; g_np_hung = false;
    g_np_eagain_after_snap = 0; g_np_silent = false; g_np_owed_n = 0;
    g_np_snaps = 0; g_np_arms = 0; g_np_flushes = 0; g_np_clunks = 0; g_np_bad_offsets = 0;
    g_np_seq = 0; g_np_arm_seq = 0; g_np_flush_seq = 0;
    g_np_snap_tag = 0; g_np_arm_tag = 0; g_np_flush_oldtag = 0xffff;
    g_np_ready_fid = 0; g_np_ready_clunked = false;
    for (int i = 0; i < NP_HOOKS; i++) {
        rendez_init(&f->r[i]);
        poll_waiter_init(&f->pw[i], &f->r[i]);
    }
    f->ops0 = dev9p_poll_op_count_for_test();

    if (p9_mq_loopback_init(fx_np_mq(), np_responder, NULL) != 0) return NULL;
    f->mq_up = true;
    if (p9_client_init(fx_np_client(), /*root_fid=*/0, 8192, p9_mq_loopback_ops_for(fx_np_mq()),
                       fx_np_recv_buf(), DEV9P_FRAME) != 0) return NULL;
    f->client_up = true;
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    if (p9_client_handshake(fx_np_client(), uname, sizeof(uname), aname, sizeof(aname), 0) != 0)
        return NULL;
    f->root = dev9p_attach_client(fx_np_client(), /*root_fid=*/0);
    if (!f->root) return NULL;
    f->ready = spoor_clone(f->root);
    if (!f->ready) return NULL;
    f->ready_loose = true;
    const char *name = "ready";
    struct Walkqid *w = dev9p.walk(f->root, f->ready, &name, 1);
    if (!w || w->spoor != f->ready) {
        if (w) walkqid_free(w);
        return NULL;
    }
    walkqid_free(w);
    if (!(f->ready->qid.type & QTPOLL)) return NULL;
    f->proc = proc_alloc();
    if (!f->proc) return NULL;
    f->fd = handle_alloc(f->proc, KOBJ_SPOOR, RIGHT_READ, f->ready);
    if (f->fd < 0) return NULL;
    f->ready_loose = false;         // the handle owns it now
    return f;
}

// In dependency order: the hooks off, the poller out of the poll core, the file
// closed (its arm cancelled), the kthread parked -- with nothing out it pumps no
// client -- and only then the client. A poller that never exits, or a kthread
// that never parks, leaves the fixture up: a leak the next setup refuses, never
// a client freed under a thread still using it.
static void np_teardown(struct np_fixture *f) {
    g_np_eagain_after_snap = 0;
    p9_mq_loopback_set_eagain_budget(fx_np_mq(), 0);
    for (int i = 0; i < NP_HOOKS; i++) poll_waiter_list_unregister(&f->pw[i]);
    if (f->poller) {
        if (!test_kthread_join_free(f->poller, &g_np_poll_exited)) return;
        f->poller = NULL;
    }
    if (f->proc) {
        f->proc->state = PROC_STATE_ZOMBIE;
        proc_free(f->proc);
        f->proc = NULL;
    }
    if (f->ready_loose) {
        spoor_clunk(f->ready);
        f->ready_loose = false;
    }
    if (f->root) {
        spoor_clunk(f->root);
        f->root = NULL;
    }
    TEST_YIELD_UNTIL(dev9p_poll_snap_count_for_test() == 0 &&
                     dev9p_poll_op_count_for_test() == f->ops0 &&
                     dev9p_poll_parked_for_test());
    if (f->client_up) {
        p9_client_destroy(fx_np_client());
        f->client_up = false;
    }
    if (f->mq_up) {
        p9_mq_loopback_destroy(fx_np_mq());
        f->mq_up = false;
    }
    g_np_live = false;
}

// More readiness clients than the poll kthread once read for: seventeen
// sessions, each with its own server and one QTPOLL file. A client is 50 KiB
// and its transport 9 KiB, so each slot is allocated, and the runner's release
// takes down what a failed test left (test_dev9p_np_release).
#define NPF_CLIENTS 17
struct npf_slot {
    struct p9_client      client;
    struct p9_mq_loopback mq;
    u8                    recv_buf[8192];
    struct Spoor         *root;
    struct Spoor         *ready;        // the walked QTPOLL file, the slot's own
    bool                  mq_up, client_up;
    struct Rendez         r;
    struct poll_waiter    pw;
    volatile u32          arms;
    volatile u16          arm_tag;
};
static struct npf_slot *g_npf[NPF_CLIENTS];
static bool             g_npf_live;
static u32              g_npf_ops0;

// The slot's server: the shared handshake, every arm held for the test
// to answer, a snapshot answered not-ready, flushes and clunks answered.
static int npf_responder(void *ctx, const u8 *req, size_t req_len,
                         u8 *resp, size_t resp_cap) {
    struct npf_slot *s = (struct npf_slot *)ctx;
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) < 0) return -1;
    if (type == P9_TVERSION || type == P9_TATTACH || type == P9_TWALK)
        return test_p9_handshake_reply(req, req_len, type, tag, resp, resp_cap);
    if (type == P9_TREAD) {
        if (req_len < P9_HDR_LEN + 4 + 8 + 4) return -1;
        if (le64_at(req + 11) & P9_POLL_SNAPSHOT) return np_rread(resp, resp_cap, tag, 0);
        s->arms++;
        s->arm_tag = tag;
        return 0;
    }
    if (type == P9_TFLUSH) return test_p9_header_reply(resp, resp_cap, P9_RFLUSH, tag);
    if (type == P9_TCLUNK) return test_p9_header_reply(resp, resp_cap, P9_RCLUNK, tag);
    return -1;
}

static bool npf_slot_up(u32 i) {
    struct npf_slot *s = kmalloc(sizeof(*s), KP_ZERO);
    if (!s) return false;
    g_npf[i] = s;
    rendez_init(&s->r);
    poll_waiter_init(&s->pw, &s->r);
    if (p9_mq_loopback_init(&s->mq, npf_responder, s) != 0) return false;
    s->mq_up = true;
    if (p9_client_init(&s->client, /*root_fid=*/0, 8192, p9_mq_loopback_ops_for(&s->mq),
                       s->recv_buf, sizeof(s->recv_buf)) != 0) return false;
    s->client_up = true;
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    if (p9_client_handshake(&s->client, uname, sizeof(uname), aname, sizeof(aname), 0) != 0)
        return false;
    s->root = dev9p_attach_client(&s->client, /*root_fid=*/0);
    if (!s->root) return false;
    s->ready = spoor_clone(s->root);
    if (!s->ready) return false;
    const char *name = "ready";
    struct Walkqid *w = dev9p.walk(s->root, s->ready, &name, 1);
    if (!w || w->spoor != s->ready) {
        if (w) walkqid_free(w);
        return false;
    }
    walkqid_free(w);
    return (s->ready->qid.type & QTPOLL) != 0;
}

static bool npf_setup(void) {
    if (g_npf_live) return false;
    g_npf_live = true;               // from here the teardown owns what is set up
    g_npf_ops0 = dev9p_poll_op_count_for_test();
    for (u32 i = 0; i < NPF_CLIENTS; i++)
        if (!npf_slot_up(i)) return false;
    return true;
}

// The hooks off, every file closed (its arm cancelled, which kicks the kthread
// off its hooks on that client), the kthread parked with nothing out -- so it
// holds no hook on any slot's lists -- and only then the clients.
static void npf_teardown(void) {
    for (u32 i = 0; i < NPF_CLIENTS; i++)
        if (g_npf[i]) poll_waiter_list_unregister(&g_npf[i]->pw);
    for (u32 i = 0; i < NPF_CLIENTS; i++) {
        struct npf_slot *s = g_npf[i];
        if (!s) continue;
        if (s->ready) {
            spoor_clunk(s->ready);
            s->ready = NULL;
        }
        if (s->root) {
            spoor_clunk(s->root);
            s->root = NULL;
        }
    }
    TEST_YIELD_UNTIL(dev9p_poll_snap_count_for_test() == 0 &&
                     dev9p_poll_op_count_for_test() == g_npf_ops0 &&
                     dev9p_poll_parked_for_test());
    for (u32 i = 0; i < NPF_CLIENTS; i++) {
        struct npf_slot *s = g_npf[i];
        if (!s) continue;
        if (s->client_up) p9_client_destroy(&s->client);
        if (s->mq_up) p9_mq_loopback_destroy(&s->mq);
        kfree(s);
        g_npf[i] = NULL;
    }
    g_npf_live = false;
}

// The runner's release, after every test (test.c): a failed test that left a
// holder registered on the shared client leaves its entry naming a client the
// next fixture reinitialises at the same address. Returns whether it did.
bool test_dev9p_wb_release(void) {
    return dev9p_wb_test_purge(fx_client()) != 0;
}

// The runner's release, after every test (test.c): a fixture a failed test left
// up is taken down before the next test sets up. Returns whether one was.
bool test_dev9p_np_release(void) {
    bool left = false;
    if (g_np_live) {
        np_teardown(&g_np);
        left = true;
    }
    if (g_npf_live) {
        npf_teardown();
        left = true;
    }
    return left;
}

// A file with no readiness server (no QTPOLL; the root is QTDIR) is POSIX
// always-ready and answered in the kernel: no snapshot is sent, no poll-state is
// allocated, and an arm registers nothing.
void test_dev9p_poll_regular_file_always_ready(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    // Everything is read, and everything the file could have set going is taken
    // back, before anything is judged: an assert returns, and a snapshot slot or
    // a hook left linked on this stack would be written by its answer.
    struct poll_snap s = {0};
    dev9p_poll_snapshot(root, (short)(POLLIN | POLLOUT), &s);
    u8   state   = __atomic_load_n(&s.state, __ATOMIC_ACQUIRE);
    bool sent    = s.remote || s.op != NULL;
    u16  revents = s.revents;
    if (s.op) dev9p_poll_snapshot_release(root, &s);
    struct Rendez r;
    rendez_init(&r);
    struct poll_waiter pw;
    poll_waiter_init(&pw, &r);
    int  armed  = dev9p_poll_arm(root, (short)POLLIN, &pw);
    bool hooked = pw.list != NULL;
    poll_waiter_list_unregister(&pw);
    struct dev9p_priv *p = dev9p_priv_of(root);
    bool stateless = p != NULL && p->poll == NULL;
    // priv_release on a NULL-poll priv is a safe no-op (idempotent with the
    // dev9p_close call teardown() triggers).
    if (stateless) dev9p_poll_priv_release(p);
    bool still_stateless = stateless && p->poll == NULL;
    // An arm that did go out is cancelled by the close; the client goes only
    // once the kthread, which may be pumping it, is parked.
    spoor_clunk(root);
    TEST_YIELD_UNTIL(dev9p_poll_snap_count_for_test() == 0 && dev9p_poll_parked_for_test());
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);

    TEST_EXPECT_EQ((u64)state, (u64)POLL_SNAP_ANSWERED, "answered in the kernel");
    TEST_ASSERT(!sent, "no snapshot sent for a regular file");
    TEST_EXPECT_EQ((u64)revents, (u64)(POLLIN | POLLOUT), "always-ready (POLLIN|POLLOUT)");
    TEST_EXPECT_EQ((s64)armed, 1L, "nothing to arm on a regular file");
    TEST_ASSERT(!hooked, "and no hook registered");
    TEST_ASSERT(stateless, "no poll-state allocated for a regular (non-QTPOLL) file");
    TEST_ASSERT(still_stateless, "priv_release on NULL poll is a no-op");
}

// THE #98 CLOSURE. A socket plainly ready at entry is reported ready by a
// timeout-0 poll: the snapshot is answered at once and the verdict waits for it.
// Before the split the only sample was a cache the fresh file did not have, so
// this returned 0 (and the vivarium widened a zero timeout to 10 ms to hide it).
// No arm is sent -- a sample-only pass arms nothing -- and nothing sleeps.
void test_dev9p_poll_snapshot_answers_at_zero_timeout(void) {
    struct np_fixture *f = np_setup();
    TEST_ASSERT(f != NULL, "fixture");
    g_np_level = POLLOUT;
    struct pollfd pfd = { .fd = f->fd, .events = POLLIN | POLLOUT, .revents = 0 };
    u64 slept0 = poll_total_slept();
    s64 r = sys_poll_for_proc(f->proc, &pfd, 1, 0);
    TEST_EXPECT_EQ(r, 1L, "a ready socket is ready at timeout 0");
    TEST_EXPECT_EQ((s64)pfd.revents, (s64)POLLOUT, "with the server's revents");
    TEST_EXPECT_EQ(poll_total_slept(), slept0, "and the call never parked");
    TEST_EXPECT_EQ((u64)g_np_snaps, (u64)1, "one snapshot read (offset | P9_POLL_SNAPSHOT)");
    TEST_EXPECT_EQ((u64)g_np_arms, (u64)0, "no arm on a sample-only pass");
    TEST_EXPECT_EQ((u64)g_np_bad_offsets, (u64)0, "no stray offset bits");
    TEST_EXPECT_EQ((u64)dev9p_poll_snap_count_for_test(), (u64)0,
                   "the snapshot was released before the call returned");
    np_teardown(f);
}

// A local fd ready at the scan does not end the pass before the remote fd's
// answer is in (poll buggy_verdict_before_settle): both are reported.
void test_dev9p_poll_local_and_remote_both_reported(void) {
    struct np_fixture *f = np_setup();
    TEST_ASSERT(f != NULL, "fixture");
    g_np_level = POLLOUT;
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create");
    hidx_t hrd = handle_alloc(f->proc, KOBJ_SPOOR, RIGHT_READ, rd);
    hidx_t hwr = handle_alloc(f->proc, KOBJ_SPOOR, RIGHT_WRITE, wr);
    TEST_ASSERT(hrd >= 0 && hwr >= 0, "pipe fds installed");
    static const u8 payload = 0x5a;
    TEST_EXPECT_EQ(wr->dev->write(wr, &payload, 1, 0), 1L, "a byte in the pipe");

    struct pollfd pfds[2] = {
        { .fd = hrd,  .events = POLLIN,  .revents = 0 },
        { .fd = f->fd, .events = POLLOUT, .revents = 0 },
    };
    u64 slept0 = poll_total_slept();
    s64 r = sys_poll_for_proc(f->proc, pfds, 2, 1000);
    TEST_EXPECT_EQ(r, 2L, "the local fd AND the remote fd are reported");
    TEST_EXPECT_EQ((s64)pfds[0].revents, (s64)POLLIN, "pipe POLLIN");
    TEST_EXPECT_EQ((s64)pfds[1].revents, (s64)POLLOUT, "socket POLLOUT");
    TEST_EXPECT_EQ(poll_total_slept(), slept0, "no park: both were ready at entry");
    np_teardown(f);
}

// A snapshot a full send ring kept off the wire is a shortage, not an answer:
// resent inside its bound, it reports the real readiness, and nothing fails safe.
void test_dev9p_poll_snapshot_shortage_is_resent(void) {
    struct np_fixture *f = np_setup();
    TEST_ASSERT(f != NULL, "fixture");
    g_np_level = POLLOUT;
    u64 fs0 = poll_total_snap_failsafes();
    p9_mq_loopback_set_eagain_budget(fx_np_mq(), 1);  // the snapshot's first send meets a full ring
    struct pollfd pfd = { .fd = f->fd, .events = POLLOUT, .revents = 0 };
    s64 r = sys_poll_for_proc(f->proc, &pfd, 1, 0);
    TEST_EXPECT_EQ((u64)p9_mq_loopback_eagain_budget(fx_np_mq()), (u64)0, "the full ring was met");
    TEST_EXPECT_EQ(r, 1L, "resent, and answered ready");
    TEST_EXPECT_EQ((s64)pfd.revents, (s64)POLLOUT, "revents POLLOUT");
    TEST_EXPECT_EQ((u64)g_np_snaps, (u64)1, "the server saw the resend, not the refused send");
    TEST_EXPECT_EQ(poll_total_snap_failsafes(), fs0, "no fail-safe");
    TEST_ASSERT(!fx_np_client()->dead, "the session survived the shortage");
    np_teardown(f);
}

#define NP_TEST_BOUND_NS  (30ull * 1000ull * 1000ull)

// With no memory for the tag table a poll still has its answers. Requests parked on the
// server hold all of the async share: a snapshot is none of them and goes out. An arm is one:
// the pool makes room for it before the lock that every poll in the machine takes, and under
// that lock it takes what is free and has nothing reclaimed.
enum { NPM_SHARE = P9_TAG_CHUNK / 4, NPM_CACHED = 128 };
static u16           g_npm_tags[4 * NPM_SHARE];
static u32           g_npm_held, g_npm_parked, g_npm_cached;
static struct larder g_npm_cache;

static void npm_hold(u32 n) {
    static u8 frame[64];
    struct p9_client *c = fx_np_client();
    spin_lock(&c->lock);
    for (; n && g_npm_held < 4u * NPM_SHARE; n--) {
        u32 size; u8 type; u16 tag;
        int len = p9_session_send_fsync(&c->session, frame, sizeof(frame), 0, 0);
        if (len <= 0 || p9_peek_header(frame, (size_t)len, &size, &type, &tag) < 0) break;
        p9_session_mark_async(&c->session, tag, true);
        g_npm_tags[g_npm_held++] = tag;
    }
    spin_unlock(&c->lock);
}

static void npm_let_go(void) {
    struct p9_client *c = fx_np_client();
    spin_lock(&c->lock);
    for (u32 i = 0; i < g_npm_held; i++) (void)p9_session_retract_unsent(&c->session, g_npm_tags[i]);
    spin_unlock(&c->lock);
    g_npm_held = 0;
}

static void npm_fill_the_pool(void) {
    u32 room = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(room);
    g_npm_parked += room;
}

// Somebody else has the room that the arm's preparation made.
static void npm_room_taken(void) {
    npm_hold(NPM_SHARE);
    npm_fill_the_pool();
    g_npm_cached = g_npm_cache.page_bufs;
}

void test_dev9p_poll_in_a_full_pool(void) {
    u8 *bytes = test_scratch(LARDER_PAGE_SIZE);
    if (!bytes) return;
    struct np_fixture *f = np_setup();
    TEST_ASSERT(f != NULL, "fixture");
    p9_session_use_pool(&fx_np_client()->session, NULL, NULL, 0);
    g_npm_held = g_npm_parked = 0;
    npm_hold(NPM_SHARE);
    u32 held = g_npm_held;
    g_np_level = POLLOUT;
    u64 fs0 = poll_total_snap_failsafes();
    poll_test_set_snap_bound_ns(1000ull * 1000ull * 1000ull);   // the real one, quiet: an answer is due
    (void)image_cache_evict_idle_for_test();
    npm_fill_the_pool();
    struct pollfd pfd = { .fd = f->fd, .events = POLLOUT, .revents = 0 };
    s64 answered = sys_poll_for_proc(f->proc, &pfd, 1, 0);
    u32 chunks0 = fx_np_client()->session.n_chunks;
    u64 fs = poll_total_snap_failsafes() - fs0;
    capacity_pool_unpark_for_test(g_npm_parked);
    poll_test_set_snap_bound_ns(0);

    // Now others have pages in their caches, and the pool has no others to give.
    larder_init(&g_npm_cache);
    larder_use_pool(&g_npm_cache);
    for (u64 i = 0; i < NPM_CACHED; i++)
        larder_page_install(&g_npm_cache, larder_gen_snapshot(&g_npm_cache), 7, i, 1, bytes, LARDER_PAGE_SIZE);
    u32 cached = g_npm_cache.page_bufs;
    g_npm_parked = 0;
    npm_fill_the_pool();
    g_np_level = 0;
    dev9p_poll_test_set_prepared(npm_room_taken);
    int lost = dev9p_poll_arm(f->ready, POLLIN, &f->pw[0]);
    u32 kept = g_npm_cache.page_bufs, held2 = g_npm_held, arms0 = g_np_arms;
    int armed = dev9p_poll_arm(f->ready, POLLIN, &f->pw[1]);
    u32 arms = g_np_arms, chunks = fx_np_client()->session.n_chunks;
    capacity_pool_unpark_for_test(g_npm_parked);
    npm_let_go();
    larder_destroy(&g_npm_cache);
    np_teardown(f);
    TEST_EXPECT_EQ(held, (u32)NPM_SHARE, "premise: parked requests hold the async share");
    TEST_EXPECT_EQ(answered, 1L, "the snapshot goes out beside them");
    TEST_ASSERT(pfd.revents == POLLOUT && fs == 0u, "with the server's answer, and no fail-safe");
    TEST_EXPECT_EQ(chunks0, 1u, "control: the table did not grow for it");
    TEST_EXPECT_EQ(cached, (u32)NPM_CACHED, "control: somebody caches pages");
    TEST_ASSERT(held2 == 2u * NPM_SHARE && g_npm_cached < cached,
                "an arm's preparation reclaims, and another takes the room");
    TEST_ASSERT(lost == 0 && arms0 == 0u, "then the arm is refused");
    TEST_EXPECT_EQ(kept, g_npm_cached, "with nothing reclaimed under the lock");
    TEST_ASSERT(armed == 1 && arms == 1u && chunks == 3u, "the next one's preparation finds room, and it goes out");
}

// A server that never answers a snapshot costs the poll a fixed bound, never
// the call's deadline (a timeout-0 call here), and never a hang: the snapshot is
// flushed, reported not ready, and counted. The bound is shortened by the test
// hook, which also keeps the fail-safe's console line (which the gates fail on)
// quiet.
void test_dev9p_poll_unanswered_snapshot_fails_safe(void) {
    struct np_fixture *f = np_setup();
    TEST_ASSERT(f != NULL, "fixture");
    g_np_level = POLLOUT;                   // ready -- but the server is hung
    g_np_hung = true;
    u64 fs0 = poll_total_snap_failsafes();
    poll_test_set_snap_bound_ns(NP_TEST_BOUND_NS);
    struct pollfd pfd = { .fd = f->fd, .events = POLLOUT, .revents = 0 };
    u64 t0 = timer_now_ns();
    s64 r = sys_poll_for_proc(f->proc, &pfd, 1, 0);
    u64 took = timer_now_ns() - t0;
    poll_test_set_snap_bound_ns(0);
    TEST_EXPECT_EQ(r, 0L, "an unanswered snapshot reports not ready");
    TEST_EXPECT_EQ((s64)pfd.revents, 0L, "revents 0");
    TEST_ASSERT(took >= NP_TEST_BOUND_NS,
                "the settle waited the fixed bound, not the call's timeout");
    TEST_EXPECT_EQ(poll_total_snap_failsafes(), fs0 + 1u, "the fail-safe was counted");
    TEST_ASSERT(g_np_flushes >= 1 && g_np_flush_oldtag == g_np_snap_tag,
                "the snapshot was flushed at the server");
    TEST_EXPECT_EQ((u64)dev9p_poll_snap_count_for_test(), (u64)0, "and released");
    np_teardown(f);
}

// A death while the server's answer is out ends the call at once and takes the snapshot
// back (specs/poll.tla SettleDeath): the slot that an answer would be written to stands in
// the frame of the pass.
#define NP_NO_BOUND_NS (600ull * 1000ull * 1000ull * 1000ull)

static void np_dying_entry(void) {
    struct pollfd pfd = { .fd = g_np_poll_fd, .events = POLLIN, .revents = 0 };
    s64 r = sys_poll_for_proc(g_np_poll_proc, &pfd, 1, -1);
    __atomic_store_n(&g_np_poll_result, r, __ATOMIC_RELEASE);
    test_thread_park_terminal(&g_np_poll_exited);
}

void test_dev9p_poll_death_in_the_settle(void) {
    struct np_fixture *f = np_setup();
    TEST_ASSERT(f != NULL, "fixture");
    g_np_hung = true;
    u64 fs0 = poll_total_snap_failsafes();
    poll_test_set_snap_bound_ns(NP_NO_BOUND_NS);
    g_np_poll_proc = f->proc; g_np_poll_fd = f->fd;
    g_np_poll_result = -999; g_np_poll_exited = false;
    struct Thread *t = thread_create(f->proc, np_dying_entry);
    TEST_ASSERT(t != NULL, "thread_create");
    int tid = t->tid;
    ready(t);
    TEST_YIELD_UNTIL_SOFT(g_np_snaps == 1 && test_thread_sleeping(f->proc, tid));
    bool waits = g_np_snaps == 1 && test_thread_sleeping(f->proc, tid);

    __atomic_store_n(&f->proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
    test_thread_wake(f->proc, tid, false);
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_np_poll_result, __ATOMIC_ACQUIRE) != -999);
    s64 result = __atomic_load_n(&g_np_poll_result, __ATOMIC_ACQUIRE);
    u64 out    = dev9p_poll_snap_count_for_test();
    bool taken = g_np_flushes >= 1 && g_np_flush_oldtag == g_np_snap_tag;
    u64 late   = poll_total_snap_failsafes() - fs0;

    // A poll that did not end has its answer now, so that the thread can be joined.
    if (result == -999) np_inject_rread(g_np_snap_tag, POLLIN);
    poll_test_set_snap_bound_ns(0);
    test_thread_join_last(f->proc, &g_np_poll_exited);
    if (!test_proc_threads_freed(f->proc)) f->proc = NULL;    // its thread may still run: left standing
    // With a snapshot left out the teardown could only wait for it in vain, and that would be
    // the failure reported: the runner's release does it after the verdict.
    if (out == 0) np_teardown(f);
    TEST_ASSERT(waits, "premise: the poll waits for the server's answer");
    TEST_EXPECT_EQ(result, 0L, "a death ends the wait for it");
    TEST_EXPECT_EQ(out, (u64)0, "no snapshot outlives the pass");
    TEST_ASSERT(taken, "it was taken back at the server");
    TEST_EXPECT_EQ(late, (u64)0, "and the bound had no part in it");
}

// The blocking path. The snapshot says not ready, so the call arms and parks;
// the socket readies and the server answers the held arm; the kthread demuxes
// it, walks the hook, and the woken poller samples again and returns. The arm's
// answer is only the wake: the verdict is the second snapshot's.
static void np_poll_entry(void) {
    struct pollfd pfd = { .fd = g_np_poll_fd, .events = POLLIN, .revents = 0 };
    u64 t0 = timer_now_ns();
    s64 r = sys_poll_for_proc(g_np_poll_proc, &pfd, 1, TEST_FAR_MS);
    g_np_poll_took    = timer_now_ns() - t0;
    g_np_poll_revents = pfd.revents;
    __atomic_store_n(&g_np_poll_result, r, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_np_poll_exited);
}

void test_dev9p_poll_arm_wakes_the_parked_poller(void) {
    struct np_fixture *f = np_setup();
    TEST_ASSERT(f != NULL, "fixture");
    g_np_poll_proc = f->proc; g_np_poll_fd = f->fd;
    g_np_poll_result = -999; g_np_poll_revents = 0; g_np_poll_took = 0;
    g_np_poll_exited = false;
    f->poller = test_kthread_create(np_poll_entry);
    TEST_ASSERT(f->poller != NULL, "thread_create");
    ready(f->poller);

    TEST_YIELD_UNTIL(g_np_arms == 1);       // parked behind a held arm
    TEST_EXPECT_EQ((u64)g_np_snaps, (u64)1, "one pass so far: snapshot, then arm");
    g_np_level = POLLIN;
    np_inject_rread(g_np_arm_tag, POLLIN);  // the server answers the arm
    TEST_YIELD_UNTIL(__atomic_load_n(&g_np_poll_result, __ATOMIC_ACQUIRE) != -999);

    TEST_EXPECT_EQ(g_np_poll_result, 1L, "the woken poller reports the socket ready");
    TEST_EXPECT_EQ((s64)g_np_poll_revents, (s64)POLLIN, "revents POLLIN");
    TEST_ASSERT(g_np_poll_took < TEST_YIELD_BUDGET_NS,
                "woken by the arm, not by the deadline");
    TEST_EXPECT_EQ((u64)g_np_snaps, (u64)2, "the verdict came from a fresh snapshot");
    np_teardown(f);
}

// An arm a full ring kept off the wire leaves the fd uncovered, so the park is
// bounded by the retry timer -- and that timer's expiry is a WAKE, not the call's
// timeout (poll buggy_no_retry, buggy_retry_is_timeout). Every arm here meets a
// full ring; the socket is ready for the fifth look. Without the timer the call
// sleeps to its deadline and has looked twice; taking the timer for the timeout
// ends it after one look. Both return 0. Counted in looks and not in time: a
// host may give this CPU no time for tens of milliseconds.
void test_dev9p_poll_retry_timer_is_a_wake(void) {
    struct np_fixture *f = np_setup();
    TEST_ASSERT(f != NULL, "fixture");
    g_np_eagain_after_snap = 1;
    g_np_rise_level = POLLIN;
    g_np_rise_after = 4;
    u64 retries0 = poll_total_arm_retries();
    u64 fs0      = poll_total_snap_failsafes();
    struct pollfd pfd = { .fd = f->fd, .events = POLLIN, .revents = 0 };
    s64 r = sys_poll_for_proc(f->proc, &pfd, 1, TEST_FAR_MS);
    TEST_EXPECT_EQ(r, 1L, "the retry woke a pass that found the socket ready");
    TEST_EXPECT_EQ((s64)pfd.revents, (s64)POLLIN, "revents POLLIN");
    TEST_EXPECT_EQ((u64)g_np_snaps, (u64)5, "four looks found nothing, the fifth the socket");
    TEST_EXPECT_EQ(poll_total_arm_retries(), retries0 + 4u, "and the timer bounded each park between them");
    TEST_EXPECT_EQ((u64)g_np_arms, (u64)0, "no arm ever reached the server");
    TEST_EXPECT_EQ(poll_total_snap_failsafes(), fs0, "no fail-safe");
    TEST_ASSERT(!fx_np_client()->dead, "the session survived every refused arm");
    np_teardown(f);
}

// A wider poller replaces the arm with one covering both. A widen that cannot
// be sent keeps the old arm, so the pollers it covers stay covered: its answer
// still wakes them. One that is sent flushes the old arm only after its
// replacement is on the wire: the flush reaches the server after the new arm.
void test_dev9p_poll_widen_keeps_the_old_arm_until_replaced(void) {
    struct np_fixture *f = np_setup();
    TEST_ASSERT(f != NULL, "fixture");
    struct poll_waiter *pw1 = &f->pw[0], *pw2 = &f->pw[1], *pw3 = &f->pw[2];

    TEST_EXPECT_EQ((s64)dev9p_poll_arm(f->ready, (short)POLLIN, pw1), 1L, "POLLIN armed");
    TEST_EXPECT_EQ((u64)g_np_arms, (u64)1, "one arm held");
    u16 first = g_np_arm_tag;
    TEST_EXPECT_EQ((s64)dev9p_poll_arm(f->ready, (short)POLLIN, pw2), 1L,
                   "a second POLLIN poller reuses it");
    TEST_EXPECT_EQ((u64)g_np_arms, (u64)1, "no new arm for covered events");

    // The widen meets a full ring. Two refusals, so that a flush sent before
    // the replacement would be refused too rather than take the only one.
    p9_mq_loopback_set_eagain_budget(fx_np_mq(), 2);
    TEST_EXPECT_EQ((s64)dev9p_poll_arm(f->ready, (short)POLLOUT, pw3), 0L,
                   "a widen that meets a full ring is uncovered");
    p9_mq_loopback_set_eagain_budget(fx_np_mq(), 0);
    np_inject_rread(first, POLLIN);         // the server answers the old arm
    TEST_YIELD_UNTIL(pw1->ready && pw2->ready);   // its pollers were still covered
    TEST_EXPECT_EQ((u64)g_np_flushes, (u64)0, "and the old arm was kept, not flushed");
    poll_waiter_list_unregister(pw1);
    poll_waiter_list_unregister(pw2);
    poll_waiter_list_unregister(pw3);      // the core's Rearm, before its next pass
    TEST_YIELD_UNTIL(dev9p_poll_op_count_for_test() == f->ops0);
    poll_waiter_init(pw1, &f->r[0]); poll_waiter_init(pw3, &f->r[2]);

    // The widen goes out; only then is the arm it replaces flushed.
    TEST_EXPECT_EQ((s64)dev9p_poll_arm(f->ready, (short)POLLIN, pw1), 1L, "POLLIN armed again");
    TEST_EXPECT_EQ((u64)g_np_arms, (u64)2, "a fresh arm");
    u16 second = g_np_arm_tag;
    TEST_EXPECT_EQ((s64)dev9p_poll_arm(f->ready, (short)POLLOUT, pw3), 1L, "the widen is sent");
    TEST_EXPECT_EQ((u64)g_np_arms, (u64)3, "a union arm went out");
    TEST_ASSERT(g_np_flushes == 1 && g_np_flush_oldtag == second, "the arm it replaced was flushed");
    TEST_ASSERT(g_np_flush_seq > g_np_arm_seq, "after the union arm reached the server");
    TEST_EXPECT_EQ((u64)dev9p_poll_op_count_for_test(), (u64)(f->ops0 + 1u),
                   "one arm linked");

    poll_waiter_list_unregister(pw1);
    poll_waiter_list_unregister(pw3);
    np_teardown(f);
}

// #294 cancel-at-close. An arm outstanding at dev9p_close is CANCELLED (Tflush)
// and the `ready`-fd Tclunk delivered -- not extinct (the pre-#294
// dev9p_poll_priv_release extincted on a live op) and not leak (the bug: the
// kthread-GC-deferred Tclunk could never reach netd, leaving the slot pinned).
// The hook comes off first, as the poll core's sweep does before it drops the
// Spoor. The collector is told to leave stranded arms alone, so the close is
// what cancels this one (the collector's own half is the next test).
void test_dev9p_poll_cancel_at_close(void) {
    struct np_fixture *f = np_setup();
    TEST_ASSERT(f != NULL, "fixture");
    struct poll_waiter *pw = &f->pw[0];
    dev9p_poll_test_gc(DEV9P_POLL_GC_SKIP);
    TEST_EXPECT_EQ((s64)dev9p_poll_arm(f->ready, (short)POLLIN, pw), 1L, "armed");
    TEST_EXPECT_EQ((u64)g_np_arms, (u64)1, "the arm is held at the server");
    u16 arm_tag = g_np_arm_tag;
    struct dev9p_priv *ncp = dev9p_priv_of(f->ready);
    TEST_ASSERT(ncp != NULL && ncp->fid_owned, "the walked Spoor owns its fid");
    u32 want_fid = ncp->fid;
    poll_waiter_list_unregister(pw);

    // Close the readiness Spoor (its only handle) with the arm still out.
    TEST_EXPECT_EQ((s64)handle_close(f->proc, f->fd), 0L, "close the ready fd");
    TEST_EXPECT_EQ((u64)dev9p_poll_op_count_for_test(), (u64)f->ops0,
                   "the arm was torn down at close (registry back to baseline)");
    TEST_ASSERT(g_np_flushes >= 1 && g_np_flush_oldtag == arm_tag,
                "the outstanding arm was cancelled (Tflush)");
    // The Tflush leaves the arm's tag awaiting_flush; the clunk still succeeds
    // because any_outstanding_on_fid does not count a flushed op.
    TEST_ASSERT(g_np_ready_clunked,
                "the `ready`-fd Tclunk was delivered at close (#294 leak fix)");
    TEST_EXPECT_EQ((u64)p9_session_fid_bound(&fx_np_client()->session, want_fid), (u64)0,
                   "the readiness fid is unbound after close");
    dev9p_poll_test_gc(DEV9P_POLL_GC_RUN);
    np_teardown(f);
}

// The collector's half of cancel-at-close, made deterministic: the kthread is
// stopped after it collects the stranded arm and before it frees it, and the
// file is closed right there. The close finds no arm to cancel, so the arm's
// read must already be flushed, or the session refuses the close's Tclunk (a
// live read still targets the fid) and the server's slot stays bound
// (net_poll_teardown BUGGY_SPLIT_GC).
void test_dev9p_poll_gc_flushes_with_the_unlink(void) {
    struct np_fixture *f = np_setup();
    TEST_ASSERT(f != NULL, "fixture");
    struct poll_waiter *pw = &f->pw[0];
    dev9p_poll_test_gc(DEV9P_POLL_GC_HOLD);
    TEST_EXPECT_EQ((s64)dev9p_poll_arm(f->ready, (short)POLLIN, pw), 1L, "armed");
    u16 arm_tag = g_np_arm_tag;
    struct dev9p_priv *ncp = dev9p_priv_of(f->ready);
    TEST_ASSERT(ncp != NULL && ncp->fid_owned, "the walked Spoor owns its fid");
    u32 want_fid = ncp->fid;
    poll_waiter_list_unregister(pw);           // the poll is over: the arm is stranded

    TEST_YIELD_UNTIL(dev9p_poll_gc_held_for_test());
    TEST_EXPECT_EQ((u64)dev9p_poll_op_count_for_test(), (u64)f->ops0,
                   "the collector took the arm off the registry");
    TEST_EXPECT_EQ((s64)handle_close(f->proc, f->fd), 0L, "close the ready fd, the kthread held");
    TEST_ASSERT(g_np_ready_clunked, "the close's Tclunk went out, not refused");
    TEST_EXPECT_EQ((u64)p9_session_fid_bound(&fx_np_client()->session, want_fid), (u64)0,
                   "the readiness fid is unbound");
    TEST_ASSERT(g_np_flushes >= 1 && g_np_flush_oldtag == arm_tag,
                "the collector had flushed the arm in the step that unlinked it");
    dev9p_poll_test_gc(DEV9P_POLL_GC_RUN);
    np_teardown(f);
}

// The answer to its snapshot ends a poll's wait, not the bound of that wait.
void test_dev9p_poll_an_answer_ends_the_settle(void) {
    struct np_fixture *f = np_setup();
    TEST_ASSERT(f != NULL, "fixture");
    g_np_hung = true;
    poll_test_set_snap_bound_ns(NP_NO_BOUND_NS);
    g_np_poll_proc = f->proc; g_np_poll_fd = f->fd;
    g_np_poll_result = -999; g_np_poll_exited = false;
    struct Thread *t = thread_create(f->proc, np_dying_entry);
    TEST_ASSERT(t != NULL, "thread_create");
    int tid = t->tid;
    ready(t);
    TEST_YIELD_UNTIL_SOFT(g_np_snaps == 1 && test_thread_sleeping(f->proc, tid));
    const bool waits = g_np_snaps == 1 && test_thread_sleeping(f->proc, tid);
    np_inject_rread(g_np_snap_tag, POLLIN);
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_np_poll_result, __ATOMIC_ACQUIRE) != -999);
    const s64 result = __atomic_load_n(&g_np_poll_result, __ATOMIC_ACQUIRE);

    if (result == -999) {                         // ended by a death, so that it can be joined
        __atomic_store_n(&f->proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
        test_thread_wake(f->proc, tid, false);
    }
    test_thread_join_last(f->proc, &g_np_poll_exited);
    poll_test_set_snap_bound_ns(0);
    if (!test_proc_threads_freed(f->proc)) f->proc = NULL;    // its thread may still run: left standing
    np_teardown(f);
    TEST_ASSERT(waits, "premise: the poll waits for the server's answer");
    TEST_EXPECT_EQ(result, 1L, "the answer ends the wait");
}

// The kthread hears of what others do to the reads it serves: another reader took an arm's answer
// off the wire, a snapshot was released, a file closed with its arm out. No frame comes that would
// wake it besides, and its clean-up timer is off (DEV9P_POLL_GC_SKIP).
static bool np_kthread_on_client(void) {
    return __atomic_load_n(&fx_np_client()->poll_hook.place, __ATOMIC_ACQUIRE) == P9_HOOK_READY &&
           dev9p_poll_parked_for_test();
}

void test_dev9p_poll_kthread_hears_of_others(void) {
    struct np_fixture *f = np_setup();
    TEST_ASSERT(f != NULL, "fixture");
    struct p9_mq_loopback *mq = fx_np_mq();
    dev9p_poll_test_gc(DEV9P_POLL_GC_SKIP);

    // Told to nobody: its reader has it already.
    const int armed = dev9p_poll_arm(f->ready, (short)POLLIN, &f->pw[0]);
    TEST_YIELD_UNTIL_SOFT(np_kthread_on_client());
    const bool on_arm = np_kthread_on_client();
    u8 frame[P9_HDR_LEN + 8];
    const int n = np_rread(frame, sizeof frame, g_np_arm_tag, POLLIN);
    spin_lock(&mq->lock);
    for (int i = 0; i < n; i++) mq->ring[mq->tail + (u32)i] = frame[i];
    mq->tail += (u32)n;
    spin_unlock(&mq->lock);
    const int pumped = p9_client_reader_pump_ready(fx_np_client());
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&f->pw[0].ready, __ATOMIC_ACQUIRE));
    const bool told = __atomic_load_n(&f->pw[0].ready, __ATOMIC_ACQUIRE);
    poll_waiter_list_unregister(&f->pw[0]);

    // One leg after the other: what the server owes comes at its end, and wakes the kthread anyway.
    g_np_hung   = true;
    g_np_silent = true;
    struct poll_snap s = { .rendez = &f->r[1] };
    dev9p_poll_snapshot(f->ready, (short)POLLIN, &s);
    TEST_YIELD_UNTIL_SOFT(np_kthread_on_client());
    const bool on_snap = np_kthread_on_client();
    dev9p_poll_snapshot_release(f->ready, &s);
    TEST_YIELD_UNTIL_SOFT(!np_kthread_on_client());
    const bool off_snap = !np_kthread_on_client();
    np_speak();
    TEST_YIELD_UNTIL_SOFT(!np_kthread_on_client());

    g_np_silent = true;
    const int again = dev9p_poll_arm(f->ready, (short)POLLIN, &f->pw[2]);
    TEST_YIELD_UNTIL_SOFT(np_kthread_on_client());
    const bool on_close = np_kthread_on_client();
    poll_waiter_list_unregister(&f->pw[2]);
    const s64 closed = handle_close(f->proc, f->fd);
    TEST_YIELD_UNTIL_SOFT(!np_kthread_on_client());
    const bool off_close = !np_kthread_on_client();
    np_speak();
    TEST_YIELD_UNTIL_SOFT(!np_kthread_on_client());
    dev9p_poll_test_gc(DEV9P_POLL_GC_RUN);
    np_teardown(f);

    TEST_ASSERT(armed == 1 && on_arm, "an arm is out and the kthread sleeps over its session");
    TEST_EXPECT_EQ(pumped, (int)P9_PUMP_PROGRESS, "another reader takes the answer");
    TEST_ASSERT(told, "the poller hears of it");
    TEST_ASSERT(on_snap, "a snapshot is out and the kthread sleeps over its session");
    TEST_ASSERT(off_snap, "released, the kthread lets the session go");
    TEST_ASSERT(again == 1 && on_close && closed == 0, "a file closes with its arm out");
    TEST_ASSERT(off_close, "the kthread lets that session go too");
}

// The kthread reads for every client with a read out. Seventeen arms are held,
// one per session; the registry is LIFO, so the first armed is the oldest. Its
// server answers, and the kthread must read that answer and wake its poller.
// Before, the kthread pumped at most sixteen clients from the newest down: the
// oldest was never read, and its poller slept to its own timeout. The newest
// answers first, as a control on the fixture, and is armed again so seventeen
// are out when the oldest answers.
void test_dev9p_poll_reads_every_client(void) {
    TEST_ASSERT(npf_setup(), "seventeen readiness sessions");
    for (u32 i = 0; i < NPF_CLIENTS; i++) {
        struct npf_slot *s = g_npf[i];
        TEST_EXPECT_EQ((s64)dev9p_poll_arm(s->ready, (short)POLLIN, &s->pw), 1L, "armed");
        TEST_EXPECT_EQ((u64)s->arms, (u64)1, "its arm held at the server");
    }
    TEST_EXPECT_EQ((u64)dev9p_poll_op_count_for_test(), (u64)(g_npf_ops0 + NPF_CLIENTS),
                   "seventeen arms linked");

    struct npf_slot *newest = g_npf[NPF_CLIENTS - 1], *oldest = g_npf[0];
    mq_inject_rread(&newest->mq, newest->arm_tag, POLLIN);
    TEST_YIELD_UNTIL(newest->pw.ready);
    poll_waiter_list_unregister(&newest->pw);
    poll_waiter_init(&newest->pw, &newest->r);
    TEST_EXPECT_EQ((s64)dev9p_poll_arm(newest->ready, (short)POLLIN, &newest->pw), 1L,
                   "the newest armed again");
    TEST_EXPECT_EQ((u64)newest->arms, (u64)2, "a fresh arm went out");
    TEST_YIELD_UNTIL(dev9p_poll_op_count_for_test() == g_npf_ops0 + NPF_CLIENTS);

    mq_inject_rread(&oldest->mq, oldest->arm_tag, POLLIN);
    TEST_YIELD_UNTIL(oldest->pw.ready);
    for (u32 i = 1; i < NPF_CLIENTS - 1; i++)
        TEST_ASSERT(!g_npf[i]->pw.ready, "no poller whose server stayed quiet was woken");
    npf_teardown();
}

// =============================================================================
// SYS_PREAD / SYS_PWRITE (#37) + SYS_WSTAT kind-gate (#47) — syscall-layer
// tests against the loopback client (the wire-visible halves).
// =============================================================================

// #37: SYS_PREAD/SYS_PWRITE put the CALLER's offset in the Tread/Twrite and
// never move the Spoor cursor; SYS_READ/SYS_WRITE keep putting the CURSOR
// there and advancing it. The loopback responder captures the wire offsets.
void test_dev9p_prw_wire_offset_and_cursor(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    TEST_ASSERT(w != NULL, "walk");
    walkqid_free(w);
    TEST_ASSERT(dev9p.open(nc, 2) != NULL, "open ORDWR");

    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, nc);
    TEST_ASSERT(fd >= 0, "handle_alloc");   // adopts nc's ref

    const u8 payload[5] = {'w','r','i','t','e'};
    u8 buf[8];

    g_twrite_req_offset = 0xdeadbeefull;
    TEST_EXPECT_EQ(sys_pwrite_for_proc(p, fd, payload, 5, 0x1234), 5L,
                   "pwrite accepted");
    TEST_EXPECT_EQ(g_twrite_req_offset, 0x1234ull,
                   "Twrite carries the caller's offset");
    TEST_EXPECT_EQ((s64)nc->offset, 0LL, "cursor untouched by pwrite");

    g_tread_req_offset = 0xdeadbeefull;
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fd, buf, 5, 0x77), 5L,
                   "pread returned payload");
    TEST_EXPECT_EQ(g_tread_req_offset, 0x77ull,
                   "Tread carries the caller's offset");
    TEST_EXPECT_EQ((s64)nc->offset, 0LL, "cursor untouched by pread");

    // The cursor path interleaves cleanly: a plain write goes at the cursor
    // (0) and advances it; a positioned write elsewhere leaves it; the next
    // plain write continues from 5.
    TEST_EXPECT_EQ(sys_write_for_proc(p, fd, payload, 5), 5L, "cursor write");
    TEST_EXPECT_EQ(g_twrite_req_offset, 0ull, "cursor write went at 0");
    TEST_EXPECT_EQ((s64)nc->offset, 5LL, "cursor advanced to 5");
    TEST_EXPECT_EQ(sys_pwrite_for_proc(p, fd, payload, 5, 9), 5L, "pwrite @9");
    TEST_EXPECT_EQ(g_twrite_req_offset, 9ull, "Twrite offset 9");
    TEST_EXPECT_EQ((s64)nc->offset, 5LL, "cursor still 5 after pwrite");
    TEST_EXPECT_EQ(sys_write_for_proc(p, fd, payload, 5), 5L, "cursor write 2");
    TEST_EXPECT_EQ(g_twrite_req_offset, 5ull,
                   "second cursor write continued at 5");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);        // releases the handle -> clunks nc's fid
    teardown(root);
}

// What a request to a conversation carries in its offset (9p_wire.h P9_DATA_*)
// reaches only a file whose server reads it there, and an open file with
// O_NONBLOCK asks that server not to wait. One fid, told marked and unmarked, so
// that the qid bit is all that differs.
void test_dev9p_prw_conversation_marks(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    TEST_ASSERT(w != NULL, "walk");
    walkqid_free(w);
    TEST_ASSERT(dev9p.open(nc, 2) != NULL, "open ORDWR");
    TEST_ASSERT(!(nc->qid.type & QTPOLL), "a file like any other");
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, nc);
    TEST_ASSERT(fd >= 0, "handle_alloc");   // adopts nc's ref

    const u8 payload[5] = {'w','r','i','t','e'};
    u8 buf[8];
    const u64 none = 0xdeadbeefull;

    // Not a conversation: refused before the server hears of it.
    g_twrite_req_offset = g_tread_req_offset = none;
    TEST_EXPECT_EQ(sys_pwrite_for_proc(p, fd, payload, 5, (s64)P9_DATA_ASK),
                   (s64)(-T_E_NOTSOCK), "a marked write to a plain file");
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fd, buf, 5, (s64)(P9_DATA_ADDR | P9_DATA_PEEK)),
                   (s64)(-T_E_NOTSOCK), "a marked read of a plain file");
    TEST_EXPECT_EQ(g_twrite_req_offset, none, "no Twrite went out");
    TEST_EXPECT_EQ(g_tread_req_offset, none, "no Tread went out");
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fd, buf, 5, (s64)(P9_DATA_ASK - 1)), 5L,
                   "one below is a position");
    TEST_EXPECT_EQ(g_tread_req_offset, P9_DATA_ASK - 1, "and goes out as one");
    TEST_EXPECT_EQ(handle_set_nonblock(p, fd, true), 0, "O_NONBLOCK on");
    TEST_EXPECT_EQ(sys_write_for_proc(p, fd, payload, 5), 5L, "cursor write");
    TEST_EXPECT_EQ(g_twrite_req_offset, 0ull, "a plain file is told nothing of it");

    // The same file, once its server says it reads marks. The cursor stands at 5.
    nc->qid.type |= QTPOLL;
    TEST_EXPECT_EQ(sys_write_for_proc(p, fd, payload, 5), 5L, "write, not waiting");
    TEST_EXPECT_EQ(g_twrite_req_offset, P9_DATA_NOWAIT, "the mark, and no cursor beside it");
    TEST_EXPECT_EQ(sys_read_for_proc(p, fd, buf, 5), 5L, "read, not waiting");
    TEST_EXPECT_EQ(g_tread_req_offset, P9_DATA_NOWAIT, "the same for a read");
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fd, buf, 5, (s64)P9_DATA_ADDR), 5L, "marked read");
    TEST_EXPECT_EQ(g_tread_req_offset, P9_DATA_ADDR | P9_DATA_NOWAIT, "both marks");
    TEST_EXPECT_EQ(handle_set_nonblock(p, fd, false), 0, "O_NONBLOCK off");
    TEST_EXPECT_EQ(sys_pwrite_for_proc(p, fd, payload, 5, (s64)P9_DATA_ADDR), 5L, "marked write");
    TEST_EXPECT_EQ(g_twrite_req_offset, P9_DATA_ADDR, "the caller's mark alone");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);        // releases the handle -> clunks nc's fid
    teardown(root);
}

// A stream takes part of a write. One that may wait goes on until all is taken, each
// further request marked as the rest of one; one that may not wait, and a write to
// any other file, gives the count of the first.
void test_dev9p_write_goes_on(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    TEST_ASSERT(w != NULL, "walk");
    walkqid_free(w);
    TEST_ASSERT(dev9p.open(nc, 2) != NULL, "open ORDWR");
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, nc);
    TEST_ASSERT(fd >= 0, "handle_alloc");   // adopts nc's ref

    static const u8 payload[7] = {'a','b','c','d','e','f','g'};
    static u8 last[8];
    const u64 rest = P9_DATA_ASK | P9_DATA_REST;
    u8 *capture = g_twrite_cap_buf;
    g_twrite_cap_buf = last;
    g_twrite_piece = 3;

    g_twrite_log_n = 0;
    s64 plain = sys_write_for_proc(p, fd, payload, 7);
    u32 plain_n = g_twrite_log_n;

    nc->qid.type |= QTPOLL;
    g_twrite_log_n = 0;
    s64 whole = sys_write_for_proc(p, fd, payload, 7);
    u32 whole_n = g_twrite_log_n;
    u64 off0 = g_twrite_off_log[0], off1 = g_twrite_off_log[1], off2 = g_twrite_off_log[2];
    u32 last_len = g_twrite_cap_len;
    u8  last_byte = last[0];

    g_twrite_log_n = 0;
    s64 marked = sys_pwrite_for_proc(p, fd, payload, 7, (s64)P9_DATA_ASK);
    u64 moff1 = g_twrite_off_log[1];

    // What stops the rest is not this writer's to hear.
    g_twrite_log_n = 0;
    g_twrite_fail_ecode = T_E_IO;
    g_twrite_fail_at = 3;
    s64 stopped = sys_write_for_proc(p, fd, payload, 7);
    u32 stopped_n = g_twrite_log_n;

    TEST_EXPECT_EQ(handle_set_nonblock(p, fd, true), 0, "O_NONBLOCK on");
    g_twrite_log_n = 0;
    s64 now = sys_write_for_proc(p, fd, payload, 7);
    u32 now_n = g_twrite_log_n;
    TEST_EXPECT_EQ(handle_set_nonblock(p, fd, false), 0, "O_NONBLOCK off");
    g_twrite_log_n = 0;
    s64 asked = sys_pwrite_for_proc(p, fd, payload, 7, (s64)P9_DATA_NOWAIT);
    u32 asked_n = g_twrite_log_n;

    // A read of no bytes: with a mark a question, without one nothing.
    u8 none[1];
    g_tread_req_offset = 0xdeadbeefull;
    s64 quiet = sys_pread_for_proc(p, fd, none, 0, 0);
    u64 quiet_off = g_tread_req_offset;
    s64 cursor = sys_read_for_proc(p, fd, none, 0);
    g_tread_file_size = 1;      // a server that honours the count
    s64 told = sys_pread_for_proc(p, fd, none, 0, (s64)P9_DATA_ASK);
    u64 told_off = g_tread_req_offset;
    g_tread_file_size = 0;

    g_twrite_cap_buf = capture;
    g_twrite_piece = g_twrite_fail_at = g_twrite_fail_ecode = 0;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);        // releases the handle -> clunks nc's fid
    teardown(root);

    TEST_EXPECT_EQ(plain, 3L, "a plain file: what the server took");
    TEST_EXPECT_EQ(plain_n, 1u, "in one Twrite");
    TEST_EXPECT_EQ(whole, 7L, "a stream: all of it");
    TEST_EXPECT_EQ(whole_n, 3u, "in three");
    TEST_ASSERT(off0 < P9_DATA_ASK, "the first is as the caller asked");
    TEST_EXPECT_EQ(off1, rest, "the second says it is the rest");
    TEST_EXPECT_EQ(off2, rest, "and the third");
    TEST_EXPECT_EQ(last_len, 1u, "the last carries the last byte");
    TEST_EXPECT_EQ(last_byte, 'g', "that one");
    TEST_EXPECT_EQ(marked, 7L, "a marked write too");
    TEST_EXPECT_EQ(moff1, rest, "keeps its mark");
    TEST_EXPECT_EQ(stopped, 6L, "an error after some bytes gives their count");
    TEST_EXPECT_EQ(stopped_n, 3u, "and ends the write");
    TEST_EXPECT_EQ(now, 3L, "O_NONBLOCK: what fits now");
    TEST_EXPECT_EQ(now_n, 1u, "and no more is asked");
    TEST_EXPECT_EQ(asked, 3L, "the same for the mark");
    TEST_EXPECT_EQ(asked_n, 1u, "alone");
    TEST_EXPECT_EQ(quiet, 0L, "a read of nothing is nothing");
    TEST_EXPECT_EQ(cursor, 0L, "at the cursor too");
    TEST_EXPECT_EQ(quiet_off, 0xdeadbeefull, "and no server hears of it");
    TEST_EXPECT_EQ(told, 0L, "with a mark it is asked");
    TEST_EXPECT_EQ(told_off, P9_DATA_ASK, "of the server");
}

// #47: SYS_WSTAT is kind-gated only. POSIX fchmod(2) works on an fd opened
// O_RDONLY -- the write authority is perm_wstat_check (the IDENTITY axis),
// not the handle rights. The loopback Rgetattr reports uid 0x1234: an
// owner-principal Proc chmods through a RIGHT_READ-only handle (pre-#47 this
// returned -1 at the rights gate); a stranger holding FULL rights is still
// denied by the identity gate -- the rights-drop opened no authority hole.
void test_dev9p_wstat_readonly_fd(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    const char *name = "file";

    struct Spoor *nc = spoor_clone(root);
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    TEST_ASSERT(w != NULL, "walk");
    walkqid_free(w);

    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->principal_id = 0x1234u;     // the owner the loopback Rgetattr reports
    p->primary_gid  = 0x5678u;
    p->caps         = 0;
    hidx_t fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, nc);
    TEST_ASSERT(fd >= 0, "handle_alloc R-only");

    g_setattr_valid = g_setattr_mode = 0xdeadbeefu;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_MODE, 0644u, 0, 0, 0, NULL), 0L,
                   "owner chmod through a READ-only handle succeeds (#47)");
    TEST_EXPECT_EQ(g_setattr_mode, 0644u, "mode reached the wire");

    // The identity gate is the live authority: a non-owner without caps is
    // denied even holding R|W rights.
    struct Spoor *nc2 = spoor_clone(root);
    struct Walkqid *w2 = dev9p.walk(root, nc2, &name, 1);
    TEST_ASSERT(w2 != NULL, "walk 2");
    walkqid_free(w2);
    struct Proc *q = proc_alloc();
    TEST_ASSERT(q != NULL, "proc_alloc q");
    q->principal_id = 0x9999u;
    q->primary_gid  = 0x9999u;
    q->caps         = 0;
    hidx_t fq = handle_alloc(q, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, nc2);
    TEST_ASSERT(fq >= 0, "handle_alloc q");
    TEST_EXPECT_EQ(sys_wstat_for_proc(q, fq, T_WSTAT_MODE, 0600u, 0, 0, 0, NULL),
                   -(s64)T_E_ACCES,
                   "non-owner chmod denied by perm_wstat_check despite R|W (EACCES)");

    // To a confined owner the handle is all there is: what it was given for reading it
    // changes in no axis.
    struct Spoor *nc3 = spoor_clone(root);
    struct Walkqid *w3 = dev9p.walk(root, nc3, &name, 1);
    TEST_ASSERT(w3 != NULL, "walk 3");
    walkqid_free(w3);
    hidx_t fw = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, nc3);
    p->territory = territory_alloc();
    TEST_ASSERT(fw >= 0 && p->territory != NULL, "handle_alloc R|W, territory_alloc");
    proc_confine(p);
    struct t_timespec tv[2] = { { 1, 0 }, { 2, 0 } };
    g_setattr_valid = 0xdeadbeefu;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_MODE, 0666u, 0, 0, 0, NULL),
                   -(s64)T_E_BADF, "a confined owner's chmod through a READ-only handle: EBADF");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_GID, 0, 0, 0x5678u, 0, NULL),
                   -(s64)T_E_BADF, "its chgrp too");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_MTIME | T_WSTAT_MTIME_SET, 0, 0, 0, 0, tv),
                   -(s64)T_E_BADF, "and its times");
    TEST_EXPECT_EQ(g_setattr_valid, 0xdeadbeefu, "the server was asked nothing");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fw, T_WSTAT_MODE, 0640u, 0, 0, 0, NULL), 0L,
                   "control: through one given for writing it may");

    q->state = PROC_STATE_ZOMBIE;
    proc_free(q);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
}

// Go Stage 5: T_WSTAT_SIZE (ftruncate). The truth table of the per-axis
// gates: SIZE is a CONTENT axis -- it requires RIGHT_WRITE on the fd (the
// POSIX write-opened-fd rule; the open-time perm_check carried the identity
// W axis) and deliberately SKIPS perm_wstat_check (which stays the sole
// authority gate for the metadata axes, #47). The u64 value must reach the
// Tsetattr wire full-width.
void test_dev9p_wstat_size(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    const char *name = "file";

    struct Spoor *nc = spoor_clone(root);
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    TEST_ASSERT(w != NULL, "walk");
    walkqid_free(w);

    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->principal_id = 0x1234u;     // the owner the loopback Rgetattr reports
    p->primary_gid  = 0x5678u;
    p->caps         = 0;
    hidx_t fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, nc);
    TEST_ASSERT(fd >= 0, "handle_alloc R|W");

    // (a) owner + R|W fd: the size reaches the wire full-width (a >4 GiB
    // value proves the u64 plumbing end to end).
    g_setattr_valid = 0xdeadbeefu; g_setattr_size = 0;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_SIZE, 0, 0, 0,
                                      0x112233445566ull, NULL), 0L,
                   "truncate through an R|W handle succeeds");
    TEST_EXPECT_EQ((u64)g_setattr_valid, (u64)T_WSTAT_SIZE,
                   "wire valid carries exactly the SIZE bit");
    TEST_EXPECT_EQ(g_setattr_size, 0x112233445566ull,
                   "wire size is the full u64");

    // (b) the s64 domain bound.
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_SIZE, 0, 0, 0,
                                      (1ull << 63), NULL), -(s64)T_E_INVAL,
                   "size past INT64_MAX rejected (EINVAL)");

    // (c) an R-only fd cannot truncate (the rights gate) -- while the SAME
    // fd still chmods (#47 unchanged; regression-guards the per-axis split).
    struct Spoor *nc2 = spoor_clone(root);
    struct Walkqid *w2 = dev9p.walk(root, nc2, &name, 1);
    TEST_ASSERT(w2 != NULL, "walk 2");
    walkqid_free(w2);
    hidx_t fr = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, nc2);
    TEST_ASSERT(fr >= 0, "handle_alloc R-only");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fr, T_WSTAT_SIZE, 0, 0, 0, 16, NULL),
                   -(s64)T_E_BADF,
                   "truncate through a READ-only handle rejected (EBADF)");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fr, T_WSTAT_MODE, 0644u, 0, 0, 0, NULL), 0L,
                   "chmod through the same READ-only handle still works");

    // (d) a NON-owner with an R|W fd truncates (size skips the identity
    // gate -- the write authority was the open) but cannot chmod, and a
    // combined SIZE|MODE call is denied whole (the metadata axis gates it).
    struct Spoor *nc3 = spoor_clone(root);
    struct Walkqid *w3 = dev9p.walk(root, nc3, &name, 1);
    TEST_ASSERT(w3 != NULL, "walk 3");
    walkqid_free(w3);
    struct Proc *q = proc_alloc();
    TEST_ASSERT(q != NULL, "proc_alloc q");
    q->principal_id = 0x9999u;
    q->primary_gid  = 0x9999u;
    q->caps         = 0;
    hidx_t fq = handle_alloc(q, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, nc3);
    TEST_ASSERT(fq >= 0, "handle_alloc q");
    TEST_EXPECT_EQ(sys_wstat_for_proc(q, fq, T_WSTAT_SIZE, 0, 0, 0, 8, NULL), 0L,
                   "non-owner truncate via a WRITE fd succeeds (open carried W)");
    TEST_EXPECT_EQ(sys_wstat_for_proc(q, fq, T_WSTAT_SIZE | T_WSTAT_MODE,
                                      0600u, 0, 0, 8, NULL), -(s64)T_E_ACCES,
                   "combined SIZE|MODE still denied by the identity gate");

    // (e) the #81 O_PATH class: a CWALKONLY handle is born RIGHT_WRITE but
    // perm_check-EXEMPT at open, so its RIGHT_WRITE is hollow -- a truncate
    // through it must be REJECTED (else it mutates a file the caller has no
    // W permission on). The SAME handle still chmods (metadata goes through
    // perm_wstat_check, the owner authority, unaffected by O_PATH).
    struct Spoor *nc4 = spoor_clone(root);
    struct Walkqid *w4 = dev9p.walk(root, nc4, &name, 1);
    TEST_ASSERT(w4 != NULL, "walk 4");
    walkqid_free(w4);
    nc4->flag |= CWALKONLY;   // model the T_OPATH born-R|W navigation handle
    hidx_t fo = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, nc4);
    TEST_ASSERT(fo >= 0, "handle_alloc O_PATH-like");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fo, T_WSTAT_SIZE, 0, 0, 0, 16, NULL),
                   -(s64)T_E_BADF,
                   "truncate through an O_PATH (CWALKONLY) handle rejected (#81, EBADF)");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fo, T_WSTAT_MODE, 0644u, 0, 0, 0, NULL), 0L,
                   "owner chmod through the O_PATH handle still works");

    q->state = PROC_STATE_ZOMBIE;
    proc_free(q);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
}

// G12 test fixture: a Proc holding one handle on the loopback's "file" (whose
// Rgetattr reports uid 0x1234, gid g_ga_gid, mode g_ga_mode).
static hidx_t wt_open(struct Spoor *root, struct Proc *p, u32 principal,
                      rights_t rights, bool opath) {
    const char *name = "file";
    struct Spoor *nc = spoor_clone(root);
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    if (!w) return -1;
    walkqid_free(w);
    if (opath) nc->flag |= CWALKONLY;
    p->principal_id = principal;
    p->primary_gid  = 0x9999u;
    p->caps         = 0;
    return handle_alloc(p, KOBJ_SPOOR, rights, nc);
}

// G12: the time bits reach the Tsetattr wire as the 9P bits they equal. An
// explicit time carries the caller's value; "now" carries the bit alone with
// zeroed fields (the server stamps its clock); a time whose _SET bit is clear
// travels as zero whatever the caller left in its slot.
void test_dev9p_wstat_times_wire(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t fd = wt_open(root, p, 0x1234u, RIGHT_READ, false);
    TEST_ASSERT(fd >= 0, "owner handle");

    struct t_timespec tv[2] = { { 100, 5 }, { 200, 999999999 } };
    const u32 both_set = T_WSTAT_ATIME | T_WSTAT_ATIME_SET |
                         T_WSTAT_MTIME | T_WSTAT_MTIME_SET;
    g_setattr_valid = 0xdeadbeefu;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, both_set, 0, 0, 0, 0, tv), 0L,
                   "owner sets both times explicitly");
    TEST_EXPECT_EQ((u64)g_setattr_valid, (u64)both_set, "wire valid = the four bits");
    TEST_EXPECT_EQ(g_setattr_atime_sec, 100ull, "wire atime sec");
    TEST_EXPECT_EQ(g_setattr_atime_nsec, 5ull, "wire atime nsec");
    TEST_EXPECT_EQ(g_setattr_mtime_sec, 200ull, "wire mtime sec");
    TEST_EXPECT_EQ(g_setattr_mtime_nsec, 999999999ull, "wire mtime nsec (the top of the range)");

    g_setattr_atime_sec = g_setattr_mtime_sec = 0xdeadull;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_ATIME | T_WSTAT_MTIME,
                                      0, 0, 0, 0, NULL), 0L,
                   "owner sets both times to now");
    TEST_EXPECT_EQ((u64)g_setattr_valid, (u64)(T_WSTAT_ATIME | T_WSTAT_MTIME),
                   "wire valid = the time bits without _SET");
    TEST_EXPECT_EQ(g_setattr_atime_sec, 0ull, "now: atime fields zeroed");
    TEST_EXPECT_EQ(g_setattr_mtime_sec, 0ull, "now: mtime fields zeroed");

    // Explicit mtime, now atime: the atime slot's 77 must not travel.
    struct t_timespec mix[2] = { { 77, 77 }, { 300, 1 } };
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_ATIME | T_WSTAT_MTIME |
                                      T_WSTAT_MTIME_SET, 0, 0, 0, 0, mix), 0L,
                   "explicit mtime with now atime");
    TEST_EXPECT_EQ(g_setattr_atime_sec, 0ull, "the unset atime slot stayed home");
    TEST_EXPECT_EQ(g_setattr_atime_nsec, 0ull, "...nsec too");
    TEST_EXPECT_EQ(g_setattr_mtime_sec, 300ull, "explicit mtime sec");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
}

// G12: the structural refusals, each EINVAL and each before the wire, one
// variable from the accepted control just above it.
void test_dev9p_wstat_times_einval(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t fd = wt_open(root, p, 0x1234u, RIGHT_READ, false);
    TEST_ASSERT(fd >= 0, "owner handle");
    const u32 am = T_WSTAT_ATIME | T_WSTAT_ATIME_SET;
    const u32 mm = T_WSTAT_MTIME | T_WSTAT_MTIME_SET;
    struct t_timespec ok[2] = { { 0, 0 }, { 0, 999999999 } };
    struct t_timespec bad[2];

    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, am | mm, 0, 0, 0, 0, ok), 0L,
                   "control: epoch atime, top-of-range mtime accepted");
    g_setattr_valid = 0xdeadbeefu;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_ATIME_SET, 0, 0, 0, 0, ok),
                   -(s64)T_E_INVAL, "ATIME_SET without ATIME");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_ATIME | T_WSTAT_MTIME_SET,
                                      0, 0, 0, 0, ok),
                   -(s64)T_E_INVAL, "MTIME_SET without MTIME (ATIME present)");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, am, 0, 0, 0, 0, NULL),
                   -(s64)T_E_INVAL, "a _SET bit with no times");
    bad[0] = ok[0]; bad[1] = ok[1]; bad[1].tv_nsec = 1000000000;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, mm, 0, 0, 0, 0, bad),
                   -(s64)T_E_INVAL, "mtime nsec 1e9");
    bad[1].tv_nsec = -1;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, mm, 0, 0, 0, 0, bad),
                   -(s64)T_E_INVAL, "mtime nsec -1");
    bad[1] = ok[1]; bad[0].tv_sec = -1;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, am, 0, 0, 0, 0, bad),
                   -(s64)T_E_INVAL, "atime before the epoch");
    // The bad atime does not matter when atime is not explicit: only a _SET
    // entry is read.
    TEST_EXPECT_EQ((u64)g_setattr_valid, 0xdeadbeefull, "no refusal reached the wire");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_ATIME | mm, 0, 0, 0, 0, bad), 0L,
                   "control: a bad atime slot is ignored when atime is now");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, (1u << 6), 0, 0, 0, 0, NULL),
                   -(s64)T_E_INVAL, "the 9P CTIME bit stays reserved");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, (1u << 9), 0, 0, 0, 0, NULL),
                   -(s64)T_E_INVAL, "the first bit past T_WSTAT_VALID");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, 0, 0, 0, 0, 0, NULL),
                   -(s64)T_E_INVAL, "an empty mask");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_MODE, 04755u, 0, 0, 0, NULL),
                   -(s64)T_E_INVAL, "setuid in the mode");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
}

// G12: who may set times, through the syscall path on the perm-enforced dev9p
// (the file is 0x1234's). A stranger may touch (both times to "now") when the
// mode grants other W, and never an explicit time or one time alone; without W,
// not even the touch. The O_PATH handle
// (chmod's route, so utimensat's) carries the times like any other. Refusals
// answer EACCES and do not reach the wire.
void test_dev9p_wstat_times_permission(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    struct Proc *q = proc_alloc();
    TEST_ASSERT(q != NULL, "proc_alloc");
    hidx_t fq = wt_open(root, q, 0x9999u, RIGHT_READ, false);
    TEST_ASSERT(fq >= 0, "stranger handle");
    struct Proc *o = proc_alloc();
    TEST_ASSERT(o != NULL, "proc_alloc o");
    hidx_t fo = wt_open(root, o, 0x9999u, RIGHT_READ | RIGHT_WRITE, true);
    TEST_ASSERT(fo >= 0, "stranger O_PATH handle");
    struct t_timespec tv[2] = { { 1, 0 }, { 2, 0 } };
    const u32 now = T_WSTAT_ATIME | T_WSTAT_MTIME;

    g_ga_mode = 0100646u;                     // other W
    g_setattr_valid = 0xdeadbeefu;
    TEST_EXPECT_EQ(sys_wstat_for_proc(q, fq, now, 0, 0, 0, 0, NULL), 0L,
                   "stranger with other-W: now");
    TEST_EXPECT_EQ((u64)g_setattr_valid, (u64)now, "...reached the wire");
    g_setattr_valid = 0xdeadbeefu;
    TEST_EXPECT_EQ(sys_wstat_for_proc(q, fq, now | T_WSTAT_MTIME_SET,
                                      0, 0, 0, 0, tv),
                   -(s64)T_E_ACCES, "stranger with other-W: explicit mtime denied");
    TEST_EXPECT_EQ(sys_wstat_for_proc(q, fq, T_WSTAT_MODE, 0666u, 0, 0, 0, NULL),
                   -(s64)T_E_ACCES, "stranger with other-W: chmod denied");
    TEST_EXPECT_EQ(sys_wstat_for_proc(q, fq, T_WSTAT_MTIME, 0, 0, 0, 0, NULL),
                   -(s64)T_E_ACCES, "stranger with other-W: now-mtime alone denied");
    TEST_EXPECT_EQ((u64)g_setattr_valid, 0xdeadbeefull,
                   "no other-W denial reached the wire");
    TEST_EXPECT_EQ(sys_wstat_for_proc(o, fo, now, 0, 0, 0, 0, NULL), 0L,
                   "stranger with other-W: now through O_PATH");

    g_ga_mode = 0100644u;                     // no W for the stranger
    larder_attr_invalidate(&fx_client()->larder, 0x33u);
    g_setattr_valid = 0xdeadbeefu;            // the O_PATH touch above reached it
    TEST_EXPECT_EQ(sys_wstat_for_proc(q, fq, now, 0, 0, 0, 0, NULL),
                   -(s64)T_E_ACCES, "stranger without W: now denied");
    TEST_EXPECT_EQ(sys_wstat_for_proc(o, fo, T_WSTAT_MTIME, 0, 0, 0, 0, NULL),
                   -(s64)T_E_ACCES, "stranger without W: now-mtime through O_PATH denied");
    TEST_EXPECT_EQ((u64)g_setattr_valid, 0xdeadbeefull,
                   "no without-W denial reached the wire");

    g_ga_mode = 0100644u;
    o->state = PROC_STATE_ZOMBIE;
    proc_free(o);
    q->state = PROC_STATE_ZOMBIE;
    proc_free(q);
    teardown(root);
}

// The phenotype's path forms apply SYS_WSTAT to a Spoor the kernel resolved for
// itself, with no descriptor behind it: the handle path's checks and policy,
// SIZE refused (no write envelope), and the caller's reference left untouched.
void test_dev9p_wstat_spoor_private(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    const char *name = "file";
    struct Spoor *nc = spoor_clone(root);
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    TEST_ASSERT(w != NULL, "walk");
    walkqid_free(w);
    nc->flag |= CWALKONLY;                    // as an O_PATH resolve leaves it
    struct Proc *o = proc_alloc();
    TEST_ASSERT(o != NULL, "proc_alloc owner");
    o->principal_id = 0x1234u; o->primary_gid = 0x9999u; o->caps = 0;
    struct Proc *q = proc_alloc();
    TEST_ASSERT(q != NULL, "proc_alloc stranger");
    q->principal_id = 0x9999u; q->primary_gid = 0x9999u; q->caps = 0;
    int ref0 = nc->ref;
    struct t_timespec tv[2] = { { 100, 5 }, { 200, 6 } };
    const u32 now = T_WSTAT_ATIME | T_WSTAT_MTIME;
    const u32 both_set = now | T_WSTAT_ATIME_SET | T_WSTAT_MTIME_SET;

    g_setattr_valid = 0xdeadbeefu;
    TEST_EXPECT_EQ(sys_wstat_spoor_for_proc(o, nc, both_set, 0, 0, 0, tv), 0L,
                   "owner sets both times on a private Spoor");
    TEST_EXPECT_EQ((u64)g_setattr_valid, (u64)both_set, "...the four bits on the wire");
    TEST_EXPECT_EQ(g_setattr_mtime_sec, 200ull, "...with the caller's mtime");
    TEST_EXPECT_EQ(sys_wstat_spoor_for_proc(o, nc, T_WSTAT_MODE, 0640u, 0, 0, NULL), 0L,
                   "owner chmod on a private Spoor");
    TEST_EXPECT_EQ(nc->ref, ref0, "the caller's reference is still the caller's");

    g_ga_mode = 0100646u;                     // other W
    larder_attr_invalidate(&fx_client()->larder, 0x33u);
    TEST_EXPECT_EQ(sys_wstat_spoor_for_proc(q, nc, now, 0, 0, 0, NULL), 0L,
                   "stranger with other-W: the touch");
    g_setattr_valid = 0xdeadbeefu;
    TEST_EXPECT_EQ(sys_wstat_spoor_for_proc(q, nc, both_set, 0, 0, 0, tv),
                   -(s64)T_E_ACCES, "stranger with other-W: explicit times denied");
    TEST_EXPECT_EQ(sys_wstat_spoor_for_proc(q, nc, T_WSTAT_MTIME, 0, 0, 0, NULL),
                   -(s64)T_E_ACCES, "stranger with other-W: now-mtime alone denied");
    TEST_EXPECT_EQ(sys_wstat_spoor_for_proc(q, nc, T_WSTAT_MODE, 0666u, 0, 0, NULL),
                   -(s64)T_E_ACCES, "stranger chmod denied");
    TEST_EXPECT_EQ((u64)g_setattr_valid, 0xdeadbeefull, "no denial reached the wire");
    g_ga_mode = 0100644u;
    larder_attr_invalidate(&fx_client()->larder, 0x33u);

    TEST_EXPECT_EQ(sys_wstat_spoor_for_proc(o, nc, T_WSTAT_SIZE, 0, 0, 0, NULL),
                   -(s64)T_E_INVAL, "SIZE refused: a resolved Spoor has no write envelope");
    TEST_EXPECT_EQ(sys_wstat_spoor_for_proc(o, nc, T_WSTAT_MTIME | T_WSTAT_MTIME_SET,
                                            0, 0, 0, NULL),
                   -(s64)T_E_INVAL, "the value checks run: a _SET bit with no times");
    TEST_EXPECT_EQ(sys_wstat_spoor_for_proc(o, NULL, now, 0, 0, 0, NULL), -1L,
                   "a null Spoor");
    TEST_EXPECT_EQ((u64)g_setattr_valid, 0xdeadbeefull, "no refusal reached the wire");
    TEST_EXPECT_EQ(nc->ref, ref0, "...and no refusal dropped the reference");

    spoor_clunk(nc);
    q->state = PROC_STATE_ZOMBIE;
    proc_free(q);
    o->state = PROC_STATE_ZOMBIE;
    proc_free(o);
    teardown(root);
}

// G12 / the 08:24Z item: SYS_WSTAT answers an errno per refusal. A handle that
// is not a Spoor is EBADF; a Dev with no .wstat_native is EOPNOTSUPP; the
// server's Tsetattr verdict crosses by value, its EPERM (-1, the pouch EIO
// sentinel) folded to EACCES and its EBADF (vote 16) to EIO; a stat that fails
// answers its errno.
void test_dev9p_wstat_errnos(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t fd = wt_open(root, p, 0x1234u, RIGHT_READ, false);
    TEST_ASSERT(fd >= 0, "owner handle");

    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd + 40, T_WSTAT_MODE, 0644u, 0, 0, 0, NULL),
                   -(s64)T_E_BADF, "an empty handle slot");
    struct Spoor *dn = spoor_alloc(&devnone);
    TEST_ASSERT(dn != NULL, "devnone Spoor");
    hidx_t fn = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, dn);
    TEST_ASSERT(fn >= 0, "devnone handle");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fn, T_WSTAT_MODE, 0644u, 0, 0, 0, NULL),
                   -(s64)T_E_OPNOTSUPP, "a Dev without .wstat_native");
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fn, T_WSTAT_MTIME, 0, 0, 0, 0, NULL),
                   -(s64)T_E_OPNOTSUPP, "...for a time too");

    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_MODE, 0644u, 0, 0, 0, NULL), 0L,
                   "control: the dev9p chmod succeeds");
    g_setattr_fail_ecode = 28;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_MODE, 0644u, 0, 0, 0, NULL),
                   -28L, "the server's ENOSPC crosses by value");
    g_setattr_fail_ecode = 30;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_MTIME, 0, 0, 0, 0, NULL),
                   -30L, "the server's EROFS crosses by value");
    g_setattr_fail_ecode = 1;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_MODE, 0644u, 0, 0, 0, NULL),
                   -(s64)T_E_ACCES, "the server's EPERM folds to EACCES");
    g_setattr_fail_ecode = 9;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_MODE, 0644u, 0, 0, 0, NULL),
                   -(s64)T_E_IO, "the server's EBADF reads EIO (vote 16)");
    g_setattr_fail_ecode = 0;

    larder_attr_invalidate(&fx_client()->larder, 0x33u);
    g_ga_fail_ecode = 2;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_MODE, 0644u, 0, 0, 0, NULL),
                   -(s64)T_E_NOENT, "the owner stat's ENOENT");
    g_ga_fail_ecode = 0;

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
}

// POUNCE (docs/POUNCE-DESIGN.md §4): dev9p.walk_attrs -> Twalkgetattr. The
// wire mechanics were proven at P-2 (test_9p_client walkgetattr); this test
// pins the VTABLE layer: the p9_attr -> t_stat conversion parity with
// dev9p_stat_native (one shared converter), the bind/partial/query fid
// discipline, and the strict nc contract.
void test_dev9p_walk_attrs(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client + root");
    TEST_ASSERT(dev9p.walk_attrs != NULL, "slot wired");

    const char  *names[2] = { "dirA", "fileB" };
    const size_t lens[2]  = { 4, 5 };

    // These sub-tests flip the wire result for the SAME path (dirA/fileB) by
    // toggling g_dev9p_wga_partial -- a non-physical change in the single-writer
    // model (a name cannot appear/vanish without a create/unlink that would
    // invalidate the Larder). Reset the L1d dentry/attr cache before each so this
    // WIRE-mechanics test exercises the wire fresh, not a stale served entry.
    struct larder *lard = &dev9p_priv_of(root)->client->larder;

    // BIND form, FULL walk: nc transitions (own fid, leaf qid), and the
    // fused attrs map exactly as dev9p_stat_native maps an Rgetattr
    // (mode/uid/gid under the valid mask; size; qid).
    {
        larder_init(lard);
        g_dev9p_wga_partial = false;
        struct Spoor *nc = spoor_clone(root);
        TEST_ASSERT(nc != NULL, "clone");
        struct t_stat sts[2];
        struct Walkqid *w = dev9p.walk_attrs(root, nc, names, lens, 2, sts);
        TEST_ASSERT(w != NULL, "full bind walk");
        TEST_EXPECT_EQ(w->nqid, 2, "both components walked");
        TEST_ASSERT(w->spoor == nc, "nc transitioned");
        TEST_EXPECT_EQ(nc->qid.path, (u64)0x21, "nc at the leaf qid (0x20+1)");
        TEST_EXPECT_EQ((u64)sts[0].qid_path, (u64)0x20, "element 0 qid");
        TEST_EXPECT_EQ((u64)sts[1].qid_path, (u64)0x21, "element 1 qid");
        TEST_EXPECT_EQ((u64)sts[1].mode, (u64)0100644u, "mode mapped");
        TEST_EXPECT_EQ((u64)sts[1].uid,  (u64)0x1111u, "uid mapped");
        TEST_EXPECT_EQ((u64)sts[1].gid,  (u64)0x2222u, "gid mapped");
        TEST_EXPECT_EQ(sts[1].size, (u64)0x201, "size mapped (0x200+1)");
        walkqid_free(w);
        spoor_clunk(nc);   // clunks the bound fid (FID-LIFECYCLE async-clunk)
        // async-clunk defers the Rclunk; drain it before the next sub-test's op
        // so the single-slot loopback is not left holding a stale reply (the real
        // system drains it via the next op's reader).
        (void)p9_client_reader_pump_ready(fx_client());
    }

    // BIND form, PARTIAL walk: the responder answers one short; the session
    // layer leaves new_fid unbound and nc must be UNTOUCHED (still sharing
    // the root's priv via the shallow clone).
    {
        larder_init(lard);
        g_dev9p_wga_partial = true;
        struct Spoor *nc = spoor_clone(root);
        TEST_ASSERT(nc != NULL, "clone");
        void *aux_before = nc->aux;
        struct t_stat sts[2];
        struct Walkqid *w = dev9p.walk_attrs(root, nc, names, lens, 2, sts);
        TEST_ASSERT(w != NULL, "partial walk returns the prefix");
        TEST_EXPECT_EQ(w->nqid, 1, "one component walked");
        TEST_ASSERT(w->spoor == NULL, "partial binds NOTHING");
        TEST_ASSERT(nc->aux == aux_before, "nc untouched (shallow aux intact)");
        TEST_EXPECT_EQ((u64)sts[0].qid_path, (u64)0x20, "prefix attrs present");
        walkqid_free(w);
        nc->aux = NULL;      // detach the shared aux; never clunk it
        spoor_unref(nc);
        g_dev9p_wga_partial = false;
    }

    // QUERY form (nc == NULL -> newfid = P9_NOFID): attrs only; no fid was
    // consumed on either end (the wire op carries NOFID; nothing to clunk).
    {
        larder_init(lard);
        g_dev9p_wga_partial = false;
        struct t_stat sts[2];
        struct Walkqid *w = dev9p.walk_attrs(root, NULL, names, lens, 2, sts);
        TEST_ASSERT(w != NULL, "query walk");
        TEST_EXPECT_EQ(w->nqid, 2, "query walked both");
        TEST_ASSERT(w->spoor == NULL, "query transitions NOTHING");
        TEST_EXPECT_EQ((u64)sts[1].uid, (u64)0x1111u, "query attrs mapped");
        walkqid_free(w);
    }

    teardown(root);
}

// POUNCE capability latch, BY ERRNO. A server that does not implement message
// 140 answers Rlerror, and WHICH code it picks is not ours to choose: our native
// servers say ENOSYS, npxf says EOPNOTSUPP. Both mean the one thing that matters
// here -- this server cannot do the fused walk -- so both must latch
// `wga_unsupported` and hand back the fallback sentinel, NOT a walk failure.
//
// Latching EOPNOTSUPP was missing until 2026-09-10, and the cost was not a
// slow path: the fused walk was reported as a WALK FAILURE, so userspace saw
// `no such file or namespace entry` and two separate investigations went after
// the wrong subsystem (first a nested-mount theory, then a spawn-inheritance
// one) because the diagnostic named a missing FILE for a missing OPERATION.
//
// THE THIRD ARM IS THE POINT. Latching on any error at all would "fix" the bug
// and silently convert every transport failure into "this server lacks POUNCE",
// which would then disable the Larder for the session (the L1e cacheability
// gate) on a single EIO. So EIO must NOT latch.
void test_dev9p_wga_unsupported_latches_by_errno(void) {
    const char  *names[1] = { "fileB" };
    const size_t lens[1]  = { 5 };

    struct {
        u32  ecode;
        bool want_latch;
        const char *what;
    } cases[] = {
        { 38, true,  "ENOSYS latches (the native-server spelling)" },
        { 95, true,  "EOPNOTSUPP latches (the npxf spelling -- the 2026-09-10 fix)" },
        { 5,  false, "EIO does NOT latch (a transport error is not a capability answer)" },
    };

    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct Spoor *root = make_open_client_and_root();
        TEST_ASSERT(root != NULL, "client + root");
        struct p9_client *cl = dev9p_priv_of(root)->client;
        TEST_ASSERT(!cl->wga_unsupported, "latch starts clear");

        g_wga_lerror_ecode = cases[i].ecode;
        struct Spoor *nc = spoor_clone(root);
        TEST_ASSERT(nc != NULL, "clone");
        struct t_stat sts[1];
        struct Walkqid *w = dev9p.walk_attrs(root, nc, names, lens, 1, sts);

        if (cases[i].want_latch) {
            TEST_ASSERT(w == DEV_WALK_ATTRS_UNSUPPORTED, cases[i].what);
            TEST_ASSERT(cl->wga_unsupported, "latched for the session");
        } else {
            TEST_ASSERT(w != DEV_WALK_ATTRS_UNSUPPORTED, cases[i].what);
            TEST_ASSERT(!cl->wga_unsupported, "a real error leaves the latch clear");
            if (w != NULL) walkqid_free(w);
        }
        // Each iteration builds a fresh client + root (make_open_client_and_root
        // re-inits the file-scope fx_client()/g_loopback), so each must be torn
        // down before the next -- and the fresh client is also what makes the
        // "latch starts clear" assertion above meaningful per case rather than
        // only on the first.
        spoor_clunk(nc);
        teardown(root);
    }
}

// L1e integration: a read on a CACHEABLE client populates the page cache; a
// re-read of the same offset is served from the cache with NO second Tread. The
// cacheability GATE: on a non-cacheable client (the default -- no walk_attrs has
// proven POUNCE support), a read is never page-cached, so the re-read RPCs (a
// netd /net stream is never served stale). The sentinel-offset trick reuses the
// loopback's Tread-offset capture as a "was a Tread sent?" probe: set it to a
// sentinel before the re-read; if the cache served, no Tread fires and it stays.
void test_dev9p_page_cache_serve_and_gate(void) {
    struct Spoor *root = make_open_client_and_root();
    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);   // per-component: leaves cacheable false
    walkqid_free(w);
    dev9p.open(nc, 0);
    u8 buf[64];

    // --- Gate OFF (cacheable=false, the default): no caching -> the re-read RPCs. ---
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    long g1 = dev9p.read(nc, buf, 64, 0);
    TEST_EXPECT_EQ((u64)g1, (u64)5, "gate-off first read");
    g_tread_req_offset = 0xDEAD;                            // sentinel
    long g2 = dev9p.read(nc, buf, 64, 0);
    TEST_EXPECT_EQ((u64)g2, (u64)5, "gate-off re-read");
    TEST_EXPECT_EQ(g_tread_req_offset, 0ull,
                   "gate-off re-read RPCs (non-cacheable client is not page-cached)");

    // --- Gate ON (cacheable=true): the re-read is served from the page cache. ---
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    long h1 = dev9p.read(nc, buf, 64, 0);                   // miss -> RPC + populate page 0
    TEST_EXPECT_EQ((u64)h1, (u64)5, "gate-on first read populates");
    TEST_ASSERT(buf[0] == 'h' && buf[4] == 'o', "populate payload correct");
    g_tread_req_offset = 0xDEAD;                            // sentinel
    long h2 = dev9p.read(nc, buf, 64, 0);                   // HIT -> served from cache
    TEST_EXPECT_EQ((u64)h2, (u64)5, "gate-on re-read serves the cached bytes");
    TEST_ASSERT(buf[0] == 'h' && buf[4] == 'o', "served payload correct");
    TEST_EXPECT_EQ(g_tread_req_offset, 0xDEADull,
                   "gate-on re-read served from the page cache (NO second Tread)");
    TEST_ASSERT(fx_client()->larder.page_hits >= 1ull, "a page hit was counted");

    // An own-write invalidates the cached page: the next read RPCs again.
    dev9p.write(nc, (const u8 *)"x", 1, 0);
    g_tread_req_offset = 0xDEAD;
    long h3 = dev9p.read(nc, buf, 64, 0);
    TEST_EXPECT_EQ((u64)h3, (u64)5, "post-write read");
    TEST_EXPECT_EQ(g_tread_req_offset, 0ull,
                   "own-write invalidated the page (post-write read RPCs)");

    larder_destroy(&fx_client()->larder);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);   // restore default for teardown
    spoor_clunk(nc);
    teardown(root);
}

// Task-#44 aligned wire read: a reader whose buffer is no page multiple (5000
// bytes here, all of which one message carries) ends each chunk in a PARTIAL
// page. Pre-fix, the partial-front page could never be
// re-populated (populate starts at aligned starts >= the read offset), so the
// hole persisted and EVERY re-read of the stream pv-missed at it and re-paid
// the wire for the whole tail. The fix wires a big unaligned read at the
// containing page's ALIGNED start (a legal short read): each chunk fully
// rewrites its predecessor's partial tail, so pass 2 serves from pages.
void test_dev9p_read_align_heals_partial(void) {
    enum { FSZ = 20000 };
    struct { u8 buf[5000]; u8 pass1[FSZ]; u8 pass2[FSZ]; } *rb = test_scratch(sizeof *rb);
    if (!rb) return;
    struct Spoor *root = make_open_client_and_root();
    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    walkqid_free(w);
    dev9p.open(nc, 0);
    g_tread_file_size = FSZ;
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);


    // Pass 1 (first touch): stream to EOF. Chunk 1 wires at 0 and ends at 5000
    // (page 1 partial, valid_len 904); chunk 2 MUST wire at the ALIGNED 4096
    // (healing page 1), not the caller's 5000.
    u64 off = 0; long n;
    u64 chunk2_wire = 0; int chunk_i = 0;
    while ((n = dev9p.read(nc, rb->buf, (long)sizeof rb->buf, (s64)off)) > 0) {
        TEST_ASSERT(off + (u64)n <= (u64)FSZ, "pass-1 bounds");
        for (long i = 0; i < n; i++) rb->pass1[off + (u64)i] = rb->buf[i];
        off += (u64)n;
        chunk_i++;
        if (chunk_i == 1) g_tread_req_offset = 0xEEEE;   // sentinel for chunk 2
        if (chunk_i == 2) chunk2_wire = g_tread_req_offset;
    }
    TEST_EXPECT_EQ(off, (u64)FSZ, "pass 1 read the whole file");
    TEST_EXPECT_EQ(chunk2_wire, 4096ull,
                   "chunk 2 wired at the ALIGNED offset (4096, not 5000)");
    bool ok = true;
    for (u64 o = 0; o < (u64)FSZ; o++)
        if (rb->pass1[o] != (u8)((o * 131u) ^ (o >> 8))) { ok = false; break; }
    TEST_ASSERT(ok, "pass-1 bytes match the pattern (the shift is byte-exact)");

    // Pass 2 (re-stream): every page serves from the cache; the ONLY wire ops
    // are the tail EOF probe (no fresh attr installed in this fixture) -- the
    // shifted probe returns got == lead (delivered exactly up to the caller's
    // offset), which is AMBIGUOUS between EOF and a mid-file short (the
    // D44-audit F1 split), so the unshifted retry confirms the EOF: exactly
    // TWO wire ops. In production a fresh attr serves the EOF with ZERO wire
    // ops (read_eof_attr_served). Pre-fix the holes persisted and the stream
    // tail re-wired every pass (>= 3 ops).
    u64 wires0 = g_tread_seen;
    off = 0;
    while ((n = dev9p.read(nc, rb->buf, (long)sizeof rb->buf, (s64)off)) > 0) {
        TEST_ASSERT(off + (u64)n <= (u64)FSZ, "pass-2 bounds");
        for (long i = 0; i < n; i++) rb->pass2[off + (u64)i] = rb->buf[i];
        off += (u64)n;
    }
    TEST_EXPECT_EQ(off, (u64)FSZ, "pass 2 read the whole file");
    TEST_EXPECT_EQ(g_tread_seen - wires0, 2ull,
                   "pass 2 wired ONLY the EOF probe + its retry (holes healed)");
    ok = true;
    for (u64 o = 0; o < (u64)FSZ; o++)
        if (rb->pass2[o] != rb->pass1[o]) { ok = false; break; }
    TEST_ASSERT(ok, "pass-2 bytes identical to pass 1");

    larder_destroy(&fx_client()->larder);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    g_tread_file_size = 0;
    spoor_clunk(nc);
    teardown(root);
}

// A read(2) goes on after a short answer of the Dev, so a chunk of more than one message
// carries comes in two reads here (8192 bytes, the payload is 8181). The first has to end
// on a page boundary. If it took all the message holds, the second would be for 11 bytes:
// a wire read that fills no page, and in every pass, since the next chunk starts behind.
void test_dev9p_read_past_a_message_fills_pages(void) {
    enum { FSZ = 4 * 8192, CHUNK = 8192 };
    struct { u8 buf[CHUNK]; } *rb = test_scratch(sizeof *rb);
    if (!rb) return;
    struct Spoor *root = make_open_client_and_root();
    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    walkqid_free(dev9p.walk(root, nc, &name, 1));
    dev9p.open(nc, 0);
    g_tread_file_size = FSZ;
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    const u32 most = p9_client_read_most(fx_client());
    bool full = true, same = true, aligned = true;
    u64  wires[2];
    for (u32 pass = 0; pass < 2; pass++) {
        const u64 before = g_tread_seen;
        for (u64 at = 0; at < FSZ; at += CHUNK) {
            long got = 0;
            for (long n = 1; got < CHUNK && n > 0; got += n > 0 ? n : 0) {
                n = dev9p.read(nc, rb->buf + got, CHUNK - got, (s64)(at + (u64)got));
                if (pass == 0) aligned &= g_tread_req_offset % 4096u == 0;
            }
            full &= got == CHUNK;
            for (u64 i = 0; i < CHUNK; i++)
                same &= rb->buf[i] == (u8)(((at + i) * 131u) ^ ((at + i) >> 8));
        }
        wires[pass] = g_tread_seen - before;
    }
    larder_destroy(&fx_client()->larder);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    g_tread_file_size = 0;
    spoor_clunk(nc);
    teardown(root);

    TEST_ASSERT(most > 4096u && most < CHUNK, "premise: a message holds a page, not a chunk");
    TEST_ASSERT(full && same, "both passes read the file");
    TEST_ASSERT(aligned, "every wire read starts a page");
    TEST_EXPECT_EQ(wires[0], (u64)(FSZ / 4096), "and none is for a few bytes");
    TEST_EXPECT_EQ(wires[1], 0ull, "so the second pass is served from pages");
}

// D44-audit F1 [P1] regression: a single Rread may legitimately short-return
// MID-FILE (the R-5 SA-F1 ground truth). If the aligned wire read's fetch
// short-returns at/below `lead`, that is NOT an EOF -- the pre-fix arm
// returned 0, manufacturing a false mid-file EOF that looping consumers
// (the REVENANT cluster fill, exec's eager segment read, userspace streams)
// treat as end-of-file. The fix retries UNSHIFTED at the caller's offset.
void test_dev9p_read_align_short_not_eof(void) {
    enum { FSZ = 20000 };
    struct { u8 buf[16384]; u8 all[FSZ]; } *rb = test_scratch(sizeof *rb);
    if (!rb) return;
    struct Spoor *root = make_open_client_and_root();
    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    walkqid_free(w);
    dev9p.open(nc, 0);
    g_tread_file_size = FSZ;
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);


    // Read 1: the server short-returns 1500 mid-file (a legal partial Rread).
    g_tread_clamp_once = 1500;
    long n1 = dev9p.read(nc, rb->buf, (long)sizeof rb->buf, 0);
    TEST_EXPECT_EQ((u64)n1, 1500ull, "read 1 accepts the mid-file short");
    for (long i = 0; i < n1; i++) rb->all[i] = rb->buf[i];

    // Read 2 at 1500 (lead=1500, wire_off=0): the shifted fetch is ALSO
    // shorted, to 1200 <= lead. Pre-fix: return 0 = a FALSE mid-file EOF.
    // Post-fix: the unshifted retry at 1500 returns real bytes.
    g_tread_clamp_once = 1200;
    long n2 = dev9p.read(nc, rb->buf, (long)sizeof rb->buf, 1500);
    TEST_ASSERT(n2 > 0, "a short-below-lead fetch is NOT an EOF (the retry serves)");
    for (long i = 0; i < n2; i++) rb->all[1500 + i] = rb->buf[i];

    // Finish the stream; the caller must receive the WHOLE file, byte-exact.
    u64 off = 1500 + (u64)n2; long n;
    while ((n = dev9p.read(nc, rb->buf, (long)sizeof rb->buf, (s64)off)) > 0) {
        TEST_ASSERT(off + (u64)n <= (u64)FSZ, "stream bounds");
        for (long i = 0; i < n; i++) rb->all[off + (u64)i] = rb->buf[i];
        off += (u64)n;
    }
    TEST_EXPECT_EQ(off, (u64)FSZ, "the stream reaches the true EOF");
    bool ok = true;
    for (u64 o = 0; o < (u64)FSZ; o++)
        if (rb->all[o] != (u8)((o * 131u) ^ (o >> 8))) { ok = false; break; }
    TEST_ASSERT(ok, "the assembled bytes match the pattern (no zero holes)");

    larder_destroy(&fx_client()->larder);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    g_tread_file_size = 0;
    spoor_clunk(nc);
    teardown(root);
}

// D44-audit F3 close: an OTRUNC open is an own-write (the server truncates) --
// dev9p_open must drop the file's cached attr + pages like dev9p_write does,
// independent of any server version-bump-on-truncate guarantee.
void test_dev9p_open_trunc_invalidates(void) {
    struct Spoor *root = make_open_client_and_root();
    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    walkqid_free(w);
    dev9p.open(nc, 0);
    g_tread_file_size = 20000;
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    struct larder *l = &fx_client()->larder;
    u8 buf[64];

    // Cache a fresh attr + page 0 for the file.
    struct t_stat st = {0};
    st.size = 20000; st.qid_path = nc->qid.path; st.qid_vers = nc->qid.vers;
    larder_attr_install(l, larder_gen_snapshot(l), nc->qid.path, nc->qid.vers, &st, NULL);
    (void)dev9p.read(nc, buf, 64, 0);            // populates nothing (<=4K, but
    u64 fsz = 0;                                  // the attr is the assertion target)
    TEST_ASSERT(larder_attr_fresh_size(l, nc->qid.path, nc->qid.vers, &fsz),
                "attr cached before the OTRUNC open");

    // A second walk to the same file, opened with OTRUNC (0x10): the open
    // must invalidate the file's cached attr (and pages).
    struct Spoor *nc2 = spoor_clone(root);
    struct Walkqid *w2 = dev9p.walk(root, nc2, &name, 1);
    walkqid_free(w2);
    dev9p.open(nc2, 0x10 | 1);                    // OWRITE | OTRUNC
    TEST_ASSERT(!larder_attr_fresh_size(l, nc->qid.path, nc->qid.vers, &fsz),
                "OTRUNC open dropped the cached attr (own-write-through)");

    larder_destroy(&fx_client()->larder);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    g_tread_file_size = 0;
    spoor_clunk(nc2);
    spoor_clunk(nc);
    teardown(root);
}

// Task-#44 attr-served EOF: a FRESH cached attr (cvers == the fid's open-time
// qid.vers -- the page-serve freshness rule) answers the sequential reader's
// final read-returns-0 probe RPC-free; absent/stale attrs stay conservative
// (the probe wires). Own-write invalidation restores the wire probe.
//
// The handle must be its file's (vote M34): one named by number (a session that
// stages names the file its plain walk reaches; this server reports no
// generation) is served. The second pass, one variable away, is a strict
// session's plain walk, which names nothing: an unnamed plain file is served no
// attribute, and the probe wires even with the fresh attr in place.
void test_dev9p_read_eof_attr_served(void) {
    for (u32 i = 0; i < 2; i++) {
        bool unnamed = i == 1;
        struct Spoor *root = make_open_client_and_root();
        if (!unnamed) {
            fx_client()->loose = true;
            __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
        }
        struct Spoor *nc = spoor_clone(root);
        const char *name = "file";
        struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
        walkqid_free(w);
        dev9p.open(nc, 0);
        g_tread_file_size = 20000;
        __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
        struct larder *l = &fx_client()->larder;
        struct dev9p_priv *np = dev9p_priv_of(nc);
        u8 wb = np ? np->wb_name : 0xff;
        u8 buf[64];

        TEST_EXPECT_EQ((u64)wb, unnamed ? (u64)DEV9P_WB_UNASKED : (u64)DEV9P_WB_NONE,
                       "premise: the handle is named by number, or (the second pass) unnamed");

        // No attr cached: the EOF probe pays a wire RPC (conservative).
        u64 w0 = g_tread_seen;
        long r = dev9p.read(nc, buf, 64, 20000);
        TEST_EXPECT_EQ((u64)r, 0ull, "EOF read returns 0");
        TEST_EXPECT_EQ(g_tread_seen - w0, 1ull, "no fresh attr -> the probe wires");

        // FRESH attr: EOF serves RPC-free; in-range reads still return bytes.
        struct t_stat st = {0};
        st.size = 20000; st.qid_path = nc->qid.path; st.qid_vers = nc->qid.vers;
        larder_attr_install(l, larder_gen_snapshot(l), nc->qid.path, nc->qid.vers, &st, NULL);
        w0 = g_tread_seen;
        r = dev9p.read(nc, buf, 64, 20000);
        TEST_EXPECT_EQ((u64)r, 0ull, "EOF read returns 0 (attr-served)");
        if (unnamed) {
            TEST_EXPECT_EQ(g_tread_seen - w0, 1ull,
                           "SECOND PASS: an unnamed plain file is served no attribute: the probe wires");
        } else {
            TEST_EXPECT_EQ(g_tread_seen - w0, 0ull, "fresh attr -> ZERO wire ops");
            r = dev9p.read(nc, buf, 64, 19990);
            TEST_EXPECT_EQ((u64)r, 10ull, "in-range read still returns bytes");

            // An own-write invalidates the attr: the next EOF probe wires again.
            dev9p.write(nc, (const u8 *)"x", 1, 0);
            w0 = g_tread_seen;
            r = dev9p.read(nc, buf, 64, 20000);
            TEST_EXPECT_EQ((u64)r, 0ull, "post-write EOF read returns 0");
            TEST_EXPECT_EQ(g_tread_seen - w0, 1ull, "post-write EOF probe wires");
        }

        larder_destroy(&fx_client()->larder);
        fx_client()->loose = false;
        __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
        g_tread_file_size = 0;
        spoor_clunk(nc);
        teardown(root);
    }
}

// =============================================================================
// FID-LIFECYCLE cached-open (docs/FID-LIFECYCLE-DESIGN.md section 3.3).
// =============================================================================

// Prime the Larder metadata for `name`: a bind-form walk_attrs latches
// cacheable + installs the dentry + attr from the wire (the canonical
// responder: qid.path 0x20, size 0x200 unless overridden), then close the
// bound Spoor + drain its deferred Rclunk so the single-slot loopback is
// clean for the next wire op.
static void co_prime(struct Spoor *root, const char *name, size_t len) {
    struct Spoor *nc = spoor_clone(root);
    TEST_ASSERT(nc != NULL, "co_prime clone");
    const char *names[1] = { name };
    size_t lens[1] = { len };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    struct Walkqid *w = dev9p.walk_attrs(root, nc, names, lens, 1, sts);
    TEST_ASSERT(w != NULL && w->spoor == nc, "co_prime bind walk");
    walkqid_free(w);
    // Drain the async Rclunk ONLY if the close actually clunked: a DIR-typed
    // prime's close DONATES the fid (G2 -- no Tclunk).
    u32 pre_clunk = g_clunk_seen;
    spoor_clunk(nc);
    if (g_clunk_seen != pre_clunk)
        (void)p9_client_reader_pump_ready(fx_client());
}

void test_dev9p_cached_open(void) {
    struct Spoor *root = make_open_client_and_root();
    struct larder *l = &fx_client()->larder;
    const char *names[1] = { "fileA" };
    size_t lens[1] = { 5 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];

    co_prime(root, "fileA", 5);

    // Pages absent -> the RPC-free hint misses; NO wire op is spent.
    g_wga_seen = 0; g_lopen_seen = 0; g_clunk_seen = 0;
    struct Spoor *miss = dev9p.open_cached(root, (const char *const *)names,
                                           lens, 1, sts);
    u32 miss_wga = g_wga_seen;

    // Install the covering page: content [0, 0x200) at cvers 0 (the canonical
    // responder's fresh version).
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 7 + 3);
    larder_page_install(l, larder_gen_snapshot(l), 0x20, 0, 0, data,
                        (u32)sizeof(data));

    u64 budget0 = dev9p_co_budget_used();

    // The cached open: exactly ONE wire op (the forced-fresh query, which binds
    // the fid the open keeps unopened: operator vote 20), no Tlopen, the fresh
    // records in sts, the budget charged.
    g_wga_seen = 0; g_wga_newfid = P9_NOFID;
    struct Spoor *co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    u32 co_wga = g_wga_seen, co_lopen = g_lopen_seen;
    struct dev9p_priv *cp = co ? dev9p_priv_of(co) : NULL;
    bool co_opened = co && (co->flag & COPEN) != 0;
    u64 co_qpath = co ? co->qid.path : 0;
    bool co_priv = cp != NULL && cp->cached_open;
    bool co_fid_kept = cp && cp->fid != P9_NOFID && cp->fid == g_wga_newfid && cp->fid_owned;
    u32 co_rfid = cp ? cp->co_rfid : 0;
    u64 sts_qpath = sts[0].qid_path, sts_size = sts[0].size;
    u64 charged = dev9p_co_budget_used() - budget0;

    // Every leg below needs the Spoor; each is captured and asserted after the
    // fixtures are back, in this order, so a red one leaves none behind.
    u8 buf[0x260];
    long r_full = -1, r_slice = -1, r_at = -1, r_past = -1;
    bool bytes_ok = false, slice_ok = false;
    u64 st1 = 1, st1_size = 0, st1_qid = 0, st2 = 1, st2_size = 0;
    s64 wsr = -1;
    u32 kept = P9_NOFID, ws_kept = P9_NOFID, fs_kept = P9_NOFID, setattr_fid = 0, ga_asked = 0;
    s64 fsr = -1;
    u32 fs_seen = 0, fs_fid = 0;
    bool w_rej = false, rd_rej = false, walk_rej = false, wa_rej = false;
    bool dw_rej = false, dwa_rej = false;
    int why_walk = 0, why_wa = 0;
    u32 clunk_seen = 0, clunk_fid = 0;
    u64 budget_after = 0;
    if (cp) {
        // Reads serve the snapshot: full, sliced, EOF at + past size.
        r_full = dev9p.read(co, buf, (long)sizeof(buf), 0);
        bytes_ok = true;
        for (u32 i = 0; i < 0x200; i++)
            if (buf[i] != data[i]) { bytes_ok = false; break; }
        r_slice = dev9p.read(co, buf, 50, 100);
        slice_ok = buf[0] == data[100] && buf[49] == data[149];
        r_at = dev9p.read(co, buf, 64, 0x200);
        r_past = dev9p.read(co, buf, 64, 5000);

        // fstat and a wstat address the kept fid, as any open's do (vote 20).
        // The walk installed the leaf's attrs, so fstat answers from the Larder.
        struct t_stat st;
        st1 = (u64)dev9p.stat_native(co, &st);
        st1_size = st.size; st1_qid = st.qid_path;
        g_setattr_fid = P9_NOFID;
        wsr = (s64)dev9p.wstat_native(co, T_WSTAT_MODE, 0644, 0, 0, 0, NULL);
        setattr_fid = g_setattr_fid;
        ws_kept = cp->fid;
        // The wstat dropped the leaf's attrs: fstat asks the server through the
        // kept fid, and reports the snapshot's size, which the reads serve.
        u32 ga0 = g_tgetattr_seen;
        st2 = (u64)dev9p.stat_native(co, &st);
        ga_asked = g_tgetattr_seen - ga0;
        st2_size = st.size;
        // A read-only fsync reaches the server (vote M22): what the open read may
        // sit uncommitted there.
        g_tfsync_seen = 0; g_tfsync_fid = P9_NOFID;
        fsr = (s64)dev9p.fsync(co, 0);
        fs_seen = g_tfsync_seen; fs_fid = g_tfsync_fid; fs_kept = cp->fid;
        w_rej = dev9p.write(co, "x", 1, 0) < 0;
        rd_rej = dev9p.readdir(co, buf, 64, 0) < 0;
        walk_rej = dev9p.walk(co, NULL, names, 1) == NULL;
        wa_rej = dev9p.walk_attrs(co, NULL, names, lens, 1, sts) == NULL;
        dw_rej = dev_walk(co, NULL, names, 1, &why_walk) == NULL;
        dwa_rej = dev_walk_attrs(co, NULL, names, lens, 1, sts, &why_wa) == NULL;

        // Close: one Tclunk, of the kept fid, and the budget released.
        kept = cp->fid;
        g_clunk_seen = 0; g_clunk_fid_n = 0;
        spoor_clunk(co);
        clunk_seen = g_clunk_seen; clunk_fid = g_clunk_fids[0];
        (void)p9_client_reader_pump_ready(fx_client());
        budget_after = dev9p_co_budget_used();
    } else if (co) {
        spoor_clunk(co);
    }
    if (miss) spoor_clunk(miss);

    larder_destroy(l);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);

    TEST_ASSERT(miss == NULL, "no pages cached -> hint miss -> NULL");
    TEST_EXPECT_EQ((u64)miss_wga, 0ull, "a hint miss costs no wire op");
    TEST_ASSERT(co != NULL, "cached-open mints the Spoor");
    TEST_EXPECT_EQ((u64)co_wga, 1ull, "exactly one wire op (the fresh query)");
    TEST_EXPECT_EQ((u64)co_lopen, 0ull, "no Tlopen");
    TEST_ASSERT(co_opened, "the Spoor is opened");
    TEST_EXPECT_EQ(co_qpath, 0x20ull, "the leaf qid");
    TEST_ASSERT(co_priv, "cached_open priv");
    TEST_ASSERT(co_fid_kept, "it keeps the fid its walk bound");
    TEST_EXPECT_EQ((u64)co_rfid, (u64)P9_NOFID, "and no read fid until a lock asks");
    TEST_EXPECT_EQ(sts_qpath, 0x20ull, "fresh sts filled for the post-scan");
    TEST_EXPECT_EQ(sts_size, 0x200ull, "fresh leaf size");
    TEST_EXPECT_EQ(charged, 0x200ull, "budget charged");
    TEST_EXPECT_EQ((u64)r_full, 0x200ull, "read serves the full snapshot");
    TEST_ASSERT(bytes_ok, "snapshot bytes verbatim");
    TEST_EXPECT_EQ((u64)r_slice, 50ull, "sliced read");
    TEST_ASSERT(slice_ok, "slice bytes");
    TEST_EXPECT_EQ((u64)r_at, 0ull, "read at size -> EOF");
    TEST_EXPECT_EQ((u64)r_past, 0ull, "read past size -> EOF");
    TEST_EXPECT_EQ(st1, 0ull, "fstat answers");
    TEST_EXPECT_EQ(st1_size, 0x200ull, "fstat size");
    TEST_EXPECT_EQ(st1_qid, 0x20ull, "fstat qid");
    TEST_EXPECT_EQ(wsr, 0ll, "a wstat on a cached-open fd succeeds");
    TEST_EXPECT_EQ((u64)setattr_fid, (u64)ws_kept, "on the kept fid");
    TEST_EXPECT_EQ(st2, 0ull, "fstat after the wstat");
    TEST_EXPECT_EQ(ga_asked, 1u, "asks the server");
    TEST_EXPECT_EQ(st2_size, 0x200ull, "with the snapshot's size, not the server's 0x100");
    TEST_ASSERT(w_rej, "write rejected");
    TEST_ASSERT(rd_rej, "readdir rejected");
    TEST_ASSERT(walk_rej, "walk FROM a cached open rejected");
    TEST_ASSERT(wa_rej, "walk_attrs FROM a cached open rejected");
    TEST_ASSERT(dw_rej, "and through the wrapper");
    TEST_EXPECT_EQ(why_walk, T_E_INVAL, "a walk from a cached open is no miss");
    TEST_ASSERT(dwa_rej, "and the fused one");
    TEST_EXPECT_EQ(why_wa, T_E_INVAL, "and neither is that");
    TEST_EXPECT_EQ((u64)clunk_seen, 1ull, "close sends one Tclunk");
    TEST_EXPECT_EQ((u64)clunk_fid, (u64)kept, "of the kept fid");
    TEST_EXPECT_EQ(budget_after, budget0, "budget uncharged at close");
    TEST_EXPECT_EQ((u64)fsr, 0ull, "fsync on a read-only cached open");
    TEST_EXPECT_EQ((u64)fs_seen, 1ull, "sends one Tfsync");
    TEST_EXPECT_EQ((u64)fs_fid, (u64)fs_kept, "on the kept fid");
}

// B1 per-attach loose mode (I-38 opt-in; docs/chase/B1-VOTE.md): a LOOSE
// client's cached-open serves a FULL hint hit with ZERO wire ops (the wga
// query skipped; the snapshot at the CACHED cvers); a hint miss still
// returns NULL without a wire op from open_cached (first touch takes the
// normal path); a STRICT client is byte-unchanged (the sibling test above
// pins its exactly-one-wire-op contract, which fails if loose leaks).
void test_dev9p_cached_open_loose(void) {
    struct Spoor *root = make_open_client_and_root();
    struct larder *l = &fx_client()->larder;
    const char *names[1] = { "fileA" };
    size_t lens[1] = { 5 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];

    co_prime(root, "fileA", 5);
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 3 + 1);
    larder_page_install(l, larder_gen_snapshot(l), 0x20, 0, 0, data,
                        (u32)sizeof(data));

    fx_client()->loose = true;
    u64 budget0 = dev9p_co_budget_used();

    // The loose fidless open: ZERO wire ops -- the B1 contract. The sts
    // post-scan records come from the caches (the same attrs the L1c base
    // X-check serves).
    g_wga_seen = 0; g_lopen_seen = 0;
    struct Spoor *co = dev9p.open_cached(root, (const char *const *)names,
                                         lens, 1, sts);
    TEST_ASSERT(co != NULL, "loose cached-open mints the fidless Spoor");
    TEST_EXPECT_EQ((u64)g_wga_seen, 0ull, "ZERO wire ops on a full hint hit");
    TEST_EXPECT_EQ((u64)g_lopen_seen, 0ull, "no Tlopen");
    struct dev9p_priv *cp = dev9p_priv_of(co);
    TEST_ASSERT(cp != NULL && cp->cached_open, "cached_open priv");
    TEST_EXPECT_EQ((u64)cp->fid, (u64)P9_NOFID, "fidless (P9_NOFID)");
    TEST_EXPECT_EQ(sts[0].qid_path, 0x20ull, "cached sts filled for the post-scan");
    TEST_EXPECT_EQ(sts[0].size, 0x200ull, "cached leaf size");
    TEST_EXPECT_EQ(dev9p_co_budget_used() - budget0, 0x207ull,
                   "budget charged: the snapshot and the run's names");

    // Reads serve the snapshot taken at the CACHED cvers.
    u8 buf[0x200];
    long r = dev9p.read(co, buf, (long)sizeof(buf), 0);
    TEST_EXPECT_EQ((u64)r, 0x200ull, "read serves the full snapshot");
    bool bytes_ok = true;
    for (u32 i = 0; i < 0x200; i++)
        if (buf[i] != data[i]) { bytes_ok = false; break; }
    TEST_ASSERT(bytes_ok, "snapshot bytes verbatim");
    spoor_clunk(co);
    TEST_EXPECT_EQ(dev9p_co_budget_used(), budget0, "budget uncharged at close");

    // A hint MISS on a loose client: NULL and STILL zero wire ops from
    // open_cached (first touch belongs to the normal path -- the loose
    // mode never invents state it has not cached).
    const char *miss[1] = { "absent" };
    size_t mlen[1] = { 6 };
    g_wga_seen = 0;
    co = dev9p.open_cached(root, (const char *const *)miss, mlen, 1, sts);
    TEST_ASSERT(co == NULL, "hint miss -> NULL on a loose client");
    TEST_EXPECT_EQ((u64)g_wga_seen, 0ull, "a loose hint miss costs no wire op");

    // An own-write invalidate drops the coverage: the next loose
    // cached-open must MISS (fall back), not serve the stale snapshot.
    larder_page_invalidate(l, 0x20);
    g_wga_seen = 0;
    co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    TEST_ASSERT(co == NULL, "own-write invalidate -> loose hint miss");
    TEST_EXPECT_EQ((u64)g_wga_seen, 0ull, "no wire op on the post-invalidate miss");

    fx_client()->loose = false;
    larder_destroy(l);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);
}

void test_dev9p_cached_open_fallbacks(void) {
    struct Spoor *root = make_open_client_and_root();
    struct larder *l = &fx_client()->larder;
    const char *names[1] = { "fileB" };
    size_t lens[1] = { 5 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i ^ 0x5a);

    co_prime(root, "fileB", 5);

    // (a) Page cvers stale vs the CACHED attr -> the hint misses; no wire op.
    larder_page_install(l, larder_gen_snapshot(l), 0x20, 0, /*cvers=*/7, data,
                        (u32)sizeof(data));
    g_wga_seen = 0;
    struct Spoor *co = dev9p.open_cached(root, (const char *const *)names,
                                         lens, 1, sts);
    TEST_ASSERT(co == NULL, "stale page cvers (hint) -> NULL");
    TEST_EXPECT_EQ((u64)g_wga_seen, 0ull, "no wire op on a hint miss");

    // (b) THE B2 REGRESSION: the hint passes (cached attr cvers 0 == page
    // cvers 0) but the SERVER's fresh version moved -> the FRESH gate must
    // fail the open. A buggy impl that trusted the locally-served attr
    // (B1/loose) would mint here and serve stale content.
    larder_page_install(l, larder_gen_snapshot(l), 0x20, 0, /*cvers=*/0, data,
                        (u32)sizeof(data));
    g_wga_vers_ov = 5;
    u64 b0 = dev9p_co_budget_used();
    g_wga_seen = 0; g_wga_newfid = P9_NOFID; g_clunk_seen = 0; g_clunk_fid_n = 0;
    co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    TEST_ASSERT(co == NULL, "fresh-cvers mismatch -> fallback (B2, not B1)");
    TEST_EXPECT_EQ((u64)g_wga_seen, 1ull, "the query DID reach the wire");
    TEST_EXPECT_EQ(dev9p_co_budget_used(), b0, "budget balanced on the miss");
    TEST_EXPECT_EQ((u64)g_clunk_seen, 1ull, "the fid the fresh walk bound goes back");
    TEST_EXPECT_EQ((u64)g_clunk_fids[0], (u64)g_wga_newfid, "that fid");
    (void)p9_client_reader_pump_ready(fx_client());
    g_wga_vers_ov = 0;

    // (c) Partial coverage: valid_len short of the required boundary (the
    // msize-clamp shape) -> the hint's coverage fails; no served hole.
    larder_page_install(l, larder_gen_snapshot(l), 0x20, 0, /*cvers=*/0, data,
                        300);
    g_wga_seen = 0;
    co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    TEST_ASSERT(co == NULL, "partial page -> coverage fails -> NULL");
    TEST_EXPECT_EQ((u64)g_wga_seen, 0ull, "no wire op on a coverage miss");

    // (d) Oversize leaf: the size cap gates at the hint; no wire op.
    g_wga_size_ov_on = true;
    g_wga_size_ov = (u64)DEV9P_CO_MAX_SIZE + 1u;
    co_prime(root, "fileB", 5);           // re-prime the attr at the new size
    g_wga_seen = 0;
    co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    TEST_ASSERT(co == NULL, "over-cap size -> NULL");
    TEST_EXPECT_EQ((u64)g_wga_seen, 0ull, "no wire op on the size gate");

    // (e) A DIRECTORY leaf with size 0 would be "trivially covered" -- the
    // type gate MUST refuse it (a minted dir-as-file Spoor would break
    // readdir). Load-bearing, not defense.
    g_wga_size_ov = 0;                    // size 0: trivially covered
    g_wga_type_ov = P9_QTDIR;
    co_prime(root, "fileB", 5);
    g_wga_seen = 0;
    co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    TEST_ASSERT(co == NULL, "a size-0 DIRECTORY leaf is refused (type gate)");
    g_wga_type_ov = 0;

    // (f) The empty FILE: size 0, plain type -> the 1-RT fidless open works
    // (no pages needed; reads are EOF immediately). (e)'s DIR-typed prime of
    // the SAME leaf is a non-physical toggle (no type-morph exists in the
    // single-writer model) -- and with G2 a bind walk is cache-servable, so
    // the stale DIR chain must be dropped or this re-prime consumes (e)'s
    // parked DIR fid instead of re-wiring (the test_dev9p_walk_attrs
    // toggle-reset discipline).
    larder_destroy(l);
    co_prime(root, "fileB", 5);           // attr: size 0, type FILE
    u64 b1 = dev9p_co_budget_used();
    g_wga_seen = 0; g_lopen_seen = 0; g_clunk_seen = 0;
    co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    TEST_ASSERT(co != NULL, "empty-file cached-open mints");
    TEST_EXPECT_EQ((u64)g_wga_seen, 1ull, "one wire op");
    u8 buf[16];
    TEST_EXPECT_EQ((u64)dev9p.read(co, buf, 16, 0), 0ull, "empty file: EOF at 0");
    spoor_clunk(co);
    TEST_EXPECT_EQ((u64)g_lopen_seen, 0ull, "no Tlopen");
    TEST_EXPECT_EQ((u64)g_clunk_seen, 1ull, "the close clunks the kept fid, and nothing else");
    (void)p9_client_reader_pump_ready(fx_client());
    TEST_EXPECT_EQ(dev9p_co_budget_used(), b1, "budget balanced (0-byte charge)");
    g_wga_size_ov_on = false;
    g_wga_size_ov = 0;

    larder_destroy(l);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);
}

// =============================================================================
// F1 write-behind (LARDER-DESIGN section 12): the wb_* suite. Every test
// runs on a LOOSE + cacheable client (the staging gate); the wire witnesses
// (g_twrite_seen / seq ordering / payload capture / pattern verify) prove
// what actually crossed vs what was staged.
// =============================================================================

// Mint a loose+cacheable client + root and create `wbfile` opened OWRITE
// (the create-born eligibility path). Returns the opened Spoor via *out;
// the caller clunks it, then teardown(root).
// A descriptor's close: the last close, then the slot's reference.
static int d9_close(struct Spoor *c) {
    int frc = dev9p.fd_close(c, true);
    int crc = spoor_clunk_rc(c);
    return frc ? frc : crc;
}

static struct Spoor *wb_make_created(struct Spoor **out_root) {
    struct Spoor *root = make_open_client_and_root();
    if (!root) return NULL;
    fx_client()->loose = true;
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    struct Spoor *nc = spoor_clone(root);
    if (!nc) { teardown(root); return NULL; }
    struct Walkqid *w = dev9p.walk(root, nc, NULL, 0);
    if (!w) { nc->aux = NULL; spoor_unref(nc); teardown(root); return NULL; }
    walkqid_free(w);
    struct Spoor *opened = dev9p.create(nc, "wbfile", 1 /*OWRITE*/, 0644u, 1000u);
    if (!opened) { spoor_clunk(nc); teardown(root); return NULL; }
    *out_root = root;
    return opened;   // == nc, transitioned to the created file
}

static void wb_test_end(struct Spoor *root) {
    fx_client()->loose = false;
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);
}

// N small appends stage wire-free; close flushes them as ONE Twrite whose
// payload is the exact concatenation, ordered BEFORE the Tclunk; the global
// budget balances back to baseline. Also pins the strict-mount non-regression:
// on a non-loose client the same create+write goes straight through.
void test_dev9p_wb_coalesce_one_twrite(void) {
    // (a) strict client: write-through, byte-identical to pre-F1.
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root (strict)");
    struct Spoor *nc = spoor_clone(root);
    struct Walkqid *w = dev9p.walk(root, nc, NULL, 0);
    TEST_ASSERT(w != NULL, "clone-walk (strict)");
    walkqid_free(w);
    struct Spoor *f = dev9p.create(nc, "wbfile", 1, 0644u, 1000u);
    TEST_ASSERT(f != NULL, "create (strict)");
    struct dev9p_priv *fp = dev9p_priv_of(f);
    TEST_ASSERT(fp != NULL && !fp->wb_eligible, "strict client: NOT wb-eligible");
    wb_wire_reset();
    u8 b[64];
    for (u32 i = 0; i < sizeof(b); i++) b[i] = wb_pat(i);
    TEST_EXPECT_EQ((u64)dev9p.write(f, b, 64, 0), 64ull, "strict write ok");
    TEST_EXPECT_EQ((u64)g_twrite_seen, 1ull, "strict client: write-through");
    (void)d9_close(f);
    teardown(root);

    // (b) loose client: 4 appends stage; close coalesces to ONE Twrite.
    root = NULL;
    f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create (loose)");
    fp = dev9p_priv_of(f);
    TEST_ASSERT(fp != NULL && fp->wb_eligible, "create-born wb-eligible");
    u64 budget0 = dev9p_wb_budget_used();
    wb_wire_reset();
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 c = 0; c < 4; c++) {
        for (u32 i = 0; i < 1000; i++) chunk[i] = wb_pat((u64)c * 1000u + i);
        TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 1000, (s64)((u64)c * 1000u)),
                       1000ull, "staged write returns count");
    }
    TEST_EXPECT_EQ((u64)g_twrite_seen, 0ull, "4 appends: ZERO wire writes");
    TEST_ASSERT(dev9p_wb_budget_used() > budget0, "staged bytes charged");
    g_twrite_pat_on = true;
    (void)d9_close(f);   // close: flush + async clunk
    TEST_EXPECT_EQ((u64)g_twrite_seen, 1ull, "close: ONE coalesced Twrite");
    TEST_EXPECT_EQ(g_twrite_cap_off, 0ull, "flush lands at offset 0");
    TEST_EXPECT_EQ((u64)g_twrite_cap_len, 4000ull, "flush carries all 4000 bytes");
    TEST_ASSERT(g_twrite_pat_ok, "payload == the exact concatenation");
    TEST_ASSERT(g_clunk_seen >= 1 && g_twrite_last_seq < g_clunk_last_seq,
                "the flush Twrite precedes the Tclunk");
    TEST_EXPECT_EQ(dev9p_wb_budget_used(), budget0, "budget balanced at close");
    wb_test_end(root);
}

// Reads on the staging fd: within the run = staged bytes wire-free (short to
// the run end); below the run (after a flush advanced the anchor) = the
// normal wire path; past the run end = falls through to the wire (never a
// synthesized EOF).
void test_dev9p_wb_overlay_read(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 1000; i++) chunk[i] = wb_pat(i);
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 1000, 0), 1000ull, "stage [0,1000)");
    wb_wire_reset();
    // Within: served from the buffer, no wire.
    u8 rb[400];
    long got = dev9p.read(f, rb, 400, 500);
    TEST_EXPECT_EQ((u64)got, 400ull, "within-run read serves 400");
    bool ok = true;
    for (u32 i = 0; i < 400 && ok; i++)
        if (rb[i] != wb_pat(500u + i)) ok = false;
    TEST_ASSERT(ok, "within-run bytes == staged content");
    TEST_EXPECT_EQ((u64)g_tread_seen + (u64)g_twrite_seen, 0ull,
                   "within-run read is fully wire-free");
    // Spanning: starts within, short-returns at the run end.
    got = dev9p.read(f, rb, 400, 800);
    TEST_EXPECT_EQ((u64)got, 200ull, "spanning read shorts at the run end");
    // Past the run end: falls through to the wire (the responder answers;
    // the point is it ASKED rather than synthesizing 0).
    wb_wire_reset();
    (void)dev9p.read(f, rb, 16, 4096);
    TEST_EXPECT_EQ((u64)g_tread_seen, 1ull, "past-run read consults the wire");
    // Flush via fsync, then stage a second run [1000,2000): a below-run read
    // serves the FLUSHED bytes wire-free (G1 write-populate: the flush
    // installs OWN pages instead of invalidating -- pre-G1 this read went to
    // the wire), a within-run read still serves staged.
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.fsync(f, 0), 0ull, "fsync flushes");
    TEST_EXPECT_EQ((u64)g_twrite_seen, 1ull, "fsync: one flush Twrite");
    for (u32 i = 0; i < 1000; i++) chunk[i] = wb_pat(1000u + i);
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 1000, 1000), 1000ull,
                   "post-flush append re-stages (anchor advanced)");
    wb_wire_reset();
    got = dev9p.read(f, rb, 100, 100);   // below the new run: flushed content
    TEST_EXPECT_EQ((u64)got, 100ull, "below-run read serves the flushed run");
    TEST_EXPECT_EQ((u64)g_tread_seen, 0ull,
                   "below-run read is wire-free (G1 own pages)");
    ok = true;
    for (u32 i = 0; i < 100 && ok; i++)
        if (rb[i] != wb_pat(100u + i)) ok = false;
    TEST_ASSERT(ok, "below-run bytes == the flushed content");
    wb_wire_reset();
    got = dev9p.read(f, rb, 100, 1500);  // within the new run
    TEST_EXPECT_EQ((u64)got, 100ull, "new-run read serves staged");
    TEST_EXPECT_EQ((u64)g_tread_seen, 0ull, "…wire-free");
    ok = true;
    for (u32 i = 0; i < 100 && ok; i++)
        if (rb[i] != wb_pat(1500u + i)) ok = false;
    TEST_ASSERT(ok, "new-run bytes correct");
    (void)d9_close(f);
    wb_test_end(root);
}

// The OTRUNC-open eligibility twin: an existing file opened OWRITE|OTRUNC on
// a loose client stages; close flushes BEFORE the Tclunk.
void test_dev9p_wb_flush_at_close(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    fx_client()->loose = true;
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    struct Spoor *nc = spoor_clone(root);
    const char *names[1] = { "fileA" };
    struct Walkqid *w = dev9p.walk(root, nc, names, 1);
    TEST_ASSERT(w != NULL && w->nqid == 1, "walk to fileA");
    walkqid_free(w);
    struct Spoor *o = dev9p.open(nc, 1 | 0x10 /*OWRITE|OTRUNC*/);
    TEST_ASSERT(o != NULL, "OTRUNC open");
    struct dev9p_priv *op = dev9p_priv_of(o);
    TEST_ASSERT(op != NULL && op->wb_eligible, "OTRUNC-born wb-eligible");
    wb_wire_reset();
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 512; i++) chunk[i] = wb_pat(i);
    TEST_EXPECT_EQ((u64)dev9p.write(o, chunk, 512, 0), 512ull, "stage");
    TEST_EXPECT_EQ((u64)g_twrite_seen, 0ull, "staged, not wired");
    g_twrite_pat_on = true;
    (void)d9_close(o);
    TEST_EXPECT_EQ((u64)g_twrite_seen, 1ull, "close flushes ONE Twrite");
    TEST_ASSERT(g_twrite_pat_ok && g_twrite_cap_len == 512,
                "flush payload correct");
    TEST_ASSERT(g_twrite_last_seq < g_clunk_last_seq,
                "flush precedes the Tclunk (the fid was live)");
    fx_client()->loose = false;
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);
}

// fsync flushes then Tfsyncs (ordered); a flush failure surfaces on fsync,
// LATCHES (subsequent write + fsync return it), drops the run, and close
// emits no further Twrite.
void test_dev9p_wb_fsync_flush_and_error(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 256; i++) chunk[i] = wb_pat(i);
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 256, 0), 256ull, "stage");
    TEST_EXPECT_EQ((u64)dev9p.fsync(f, 0), 0ull, "fsync ok");
    TEST_EXPECT_EQ((u64)g_twrite_seen, 1ull, "fsync flushed the run");
    TEST_ASSERT(g_tfsync_last_seq > g_twrite_last_seq,
                "the flush Twrite precedes the Tfsync");
    // Stage again; inject a one-shot ENOSPC on the flush Twrite.
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 256, 256), 256ull, "re-stage");
    g_twrite_fail_ecode = 28;   // ENOSPC
    long fe = dev9p.fsync(f, 0);
    TEST_EXPECT_EQ((u64)(-fe), 28ull, "fsync surfaces the flush ENOSPC");
    // Latched: write + fsync keep returning it; the run is dropped.
    TEST_EXPECT_EQ((u64)(-dev9p.write(f, chunk, 256, 512)), 28ull,
                   "subsequent write returns the latched errno");
    fe = dev9p.fsync(f, 0);
    TEST_EXPECT_EQ((u64)(-fe), 28ull, "subsequent fsync returns the latch");
    u32 tw_before_close = g_twrite_seen;
    int crc = d9_close(f);
    TEST_EXPECT_EQ((u64)g_twrite_seen, (u64)tw_before_close,
                   "close emits no Twrite (the run was dropped)");
    TEST_EXPECT_EQ((u64)(s64)crc, (u64)(s64)-28,
                   "the last close returns the latched errno too");
    wb_test_end(root);
}

// Only the kernel's handle gate answers EBADF (docs/ERRORS.md): a flush
// Twrite the server answers EBADF surfaces on the LIVE file's fsync, and on
// its close, as EIO. The control, one variable away, is
// wb_fsync_flush_and_error: its ENOSPC crosses as itself.
void test_dev9p_wb_server_ebadf_reads_eio(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 256; i++) chunk[i] = wb_pat(i);
    wb_wire_reset();
    long we = dev9p.write(f, chunk, 256, 0);
    g_twrite_fail_ecode = T_E_BADF;
    long fe = dev9p.fsync(f, 0);
    u32 seen = g_twrite_seen;
    g_twrite_fail_ecode = 0;
    int crc = d9_close(f);
    wb_test_end(root);

    TEST_EXPECT_EQ((u64)we, 256ull, "stage");
    TEST_EXPECT_EQ((u64)seen, 1ull, "the fsync's flush Twrite went out");
    TEST_EXPECT_EQ((u64)(-fe), (u64)T_E_IO, "a server's EBADF on the flush reads EIO");
    TEST_EXPECT_EQ((u64)(s64)crc, (u64)(s64)-T_E_IO, "the close returns the latched EIO");
}

// The close flush's failure is the close's result. The control, one variable
// away: the same staged run, flushed without a failure, closes with 0.
void test_dev9p_wb_close_returns_flush_error(void) {
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 256; i++) chunk[i] = wb_pat(i);

    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create (control)");
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 256, 0), 256ull, "stage (control)");
    int crc = d9_close(f);
    TEST_EXPECT_EQ((u64)g_twrite_seen, 1ull, "the close flushed (control)");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "a close whose flush succeeds returns 0");
    wb_test_end(root);

    root = NULL;
    f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 256, 0), 256ull, "stage");
    g_twrite_fail_ecode = 28;   // ENOSPC
    crc = d9_close(f);
    TEST_EXPECT_EQ((u64)g_twrite_seen, 1ull, "the close flushed");
    TEST_EXPECT_EQ((u64)(s64)crc, (u64)(s64)-28,
                   "a close whose flush fails returns its errno");
    wb_test_end(root);
}

// A thread that dies inside a flushing call cannot send: a death refuses the
// sender. The run it was flushing stays staged and unlatched -- write()
// already reported those bytes written -- and the last close flushes it. The
// control, one variable away: the same fsync on a live thread flushes.
static struct Spoor     *g_wbd_spoor;
static int               g_wbd_rc;
static struct test_dying g_wbd_thread;

static void wbd_fsync(void *arg) {
    (void)arg;
    g_wbd_rc = dev9p.fsync(g_wbd_spoor, 0);
}

void test_dev9p_wb_dying_flush_keeps_run(void) {
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 256; i++) chunk[i] = wb_pat(i);

    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create (control)");
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 256, 0), 256ull, "stage (control)");
    TEST_EXPECT_EQ((u64)(s64)dev9p.fsync(f, 0), 0ull, "a live fsync succeeds (control)");
    TEST_EXPECT_EQ((u64)g_twrite_seen, 1ull, "and flushes the run (control)");
    TEST_EXPECT_EQ((u64)(s64)d9_close(f), 0ull, "close (control)");
    wb_test_end(root);

    root = NULL;
    f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 256, 0), 256ull, "stage");
    g_wbd_spoor = f;
    g_wbd_rc    = 0;
    TEST_ASSERT(test_dying_start(&g_wbd_thread, wbd_fsync, NULL, /*dead_now=*/true),
                "a dying thread");
    TEST_YIELD_UNTIL(test_dying_done(&g_wbd_thread));
    test_dying_reap(&g_wbd_thread);
    u32 seen_dying = g_twrite_seen;
    int frc        = g_wbd_rc;
    int crc        = d9_close(f);
    u32 seen       = g_twrite_seen;
    u32 cap_len    = g_twrite_cap_len;
    u64 cap_off    = g_twrite_cap_off;
    wb_test_end(root);

    TEST_ASSERT(frc < 0, "the dying fsync fails");
    TEST_EXPECT_EQ((u64)seen_dying, 0ull, "a death refused its Twrite: nothing on the wire");
    TEST_EXPECT_EQ((u64)seen, 1ull, "the last close flushed the kept run");
    TEST_EXPECT_EQ((u64)cap_len, 256ull, "all 256 bytes");
    TEST_EXPECT_EQ(cap_off, 0ull, "at offset 0");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "and the close reports nothing lost");
}

// A metadata write drops the append anchor, but a death that ends its flush
// keeps the run, and the priv must go on staging it: overlaying it on read,
// flushing it on fsync, and taking appends onto its end, for another Proc
// sharing the fd too (the truncate was never sent). The live write and fsync
// stand in for that sharer.
static void wbd_truncate(void *arg) {
    (void)arg;
    g_wbd_rc = dev9p.wstat_native(g_wbd_spoor, T_WSTAT_SIZE, 0, 0, 0, 0, NULL);
}

void test_dev9p_wb_dying_wstat_keeps_staging(void) {
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 256; i++) chunk[i] = wb_pat(i);

    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 256, 0), 256ull, "stage");
    g_wbd_spoor = f;
    g_wbd_rc    = 0;
    TEST_ASSERT(test_dying_start(&g_wbd_thread, wbd_truncate, NULL, /*dead_now=*/true),
                "a dying thread");
    TEST_YIELD_UNTIL(test_dying_done(&g_wbd_thread));
    test_dying_reap(&g_wbd_thread);
    u32 seen_dying = g_twrite_seen;
    long arc       = dev9p.write(f, chunk, 64, 256);
    u32 seen_app   = g_twrite_seen;
    int frc        = dev9p.fsync(f, 0);
    u32 seen       = g_twrite_seen;
    u32 cap_len    = g_twrite_cap_len;
    int crc        = d9_close(f);
    wb_test_end(root);

    TEST_ASSERT(g_wbd_rc < 0, "the dying truncate fails");
    TEST_EXPECT_EQ((u64)seen_dying, 0ull, "a death refused its flush: nothing on the wire");
    TEST_EXPECT_EQ((u64)arc, 64ull, "an append onto the kept run is taken");
    TEST_EXPECT_EQ((u64)seen_app, 0ull, "and staged onto it");
    TEST_EXPECT_EQ((u64)(s64)frc, 0ull, "a live fsync after it succeeds");
    TEST_EXPECT_EQ((u64)seen, 1ull, "and flushes the run the truncate kept");
    TEST_EXPECT_EQ((u64)cap_len, 320ull, "all 320 bytes, the append's too");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "and the close reports nothing lost");
}

// A metadata write stops staging but keeps the error latch reporting: a flush
// the server refused dropped the run, and every later write and fsync -- not
// only the last close -- must go on saying so (the NFS model). The latch is
// read only on an eligible priv, so stopping staging must not clear that.
void test_dev9p_wb_wstat_keeps_the_latch(void) {
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 256; i++) chunk[i] = wb_pat(i);

    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 256, 0), 256ull, "stage");
    g_twrite_fail_ecode = 28;   // ENOSPC on the flush Twrite
    long fe0 = dev9p.fsync(f, 0);
    int  wrc = dev9p.wstat_native(f, T_WSTAT_MODE, 0600u, 0, 0, 0, NULL);
    long we  = dev9p.write(f, chunk, 256, 256);
    long fe1 = dev9p.fsync(f, 0);
    int  crc = d9_close(f);
    wb_test_end(root);

    TEST_EXPECT_EQ((u64)(-fe0), 28ull, "the flush's ENOSPC is latched");
    TEST_EXPECT_EQ((u64)(s64)wrc, 0ull, "the wstat itself succeeds");
    TEST_EXPECT_EQ((u64)(-we), 28ull, "a write after it still returns the latch");
    TEST_EXPECT_EQ((u64)(-fe1), 28ull, "and so does an fsync");
    TEST_EXPECT_EQ((u64)(s64)crc, (u64)(s64)-28, "and the last close");
}

// A Loom registration whose flush a death ends fails, with nothing installed:
// the registered table must never name a priv with a run still staged. The
// priv keeps the run (the live fsync, standing in for another holder of the
// fd, flushes it) and is left as it was, so it goes on staging appends.
static struct Loom *g_wbd_loom;

static void wbd_register(void *arg) {
    (void)arg;
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    spoor_ref(g_wbd_spoor);                       // the table would adopt it
    g_wbd_rc = loom_register_handles(g_wbd_loom, &g_wbd_spoor, &rt, 1);
    if (g_wbd_rc != 0) spoor_clunk(g_wbd_spoor);
}

void test_dev9p_wb_dying_loom_register_keeps_staging(void) {
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 256; i++) chunk[i] = wb_pat(i);

    u64 budget0 = dev9p_wb_budget_used();
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    g_wbd_loom = loom_create(8, 16, false);
    TEST_ASSERT(g_wbd_loom != NULL, "loom_create");
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 256, 0), 256ull, "stage");
    g_wbd_spoor = f;
    g_wbd_rc    = 0;
    TEST_ASSERT(test_dying_start(&g_wbd_thread, wbd_register, NULL, /*dead_now=*/true),
                "a dying thread");
    TEST_YIELD_UNTIL(test_dying_done(&g_wbd_thread));
    test_dying_reap(&g_wbd_thread);
    bool empty     = g_wbd_loom->reg[0].spoor == NULL;
    loom_unref(g_wbd_loom);
    struct dev9p_priv *fp = dev9p_priv_of(f);
    u32 kept       = fp ? fp->wb_len : 0;
    u32 seen_dying = g_twrite_seen;
    int frc        = dev9p.fsync(f, 0);
    u32 seen       = g_twrite_seen;
    u32 cap_len    = g_twrite_cap_len;
    long arc       = dev9p.write(f, chunk, 64, 256);
    u32 seen_app   = g_twrite_seen;
    int crc        = d9_close(f);
    wb_test_end(root);
    u64 budget     = dev9p_wb_budget_used();

    TEST_EXPECT_EQ((u64)(s64)g_wbd_rc, (u64)(s64)-P9_E_IO,
                   "the dying registration returns the refused send's EIO");
    TEST_ASSERT(empty, "and installs nothing");
    TEST_EXPECT_EQ((u64)kept, 256ull, "the run stays staged");
    TEST_EXPECT_EQ((u64)seen_dying, 0ull, "a death refused its flush: nothing on the wire");
    TEST_EXPECT_EQ((u64)(s64)frc, 0ull, "a live fsync after it succeeds");
    TEST_EXPECT_EQ((u64)seen, 1ull, "and flushes the run the registration kept");
    TEST_EXPECT_EQ((u64)cap_len, 256ull, "all 256 bytes");
    TEST_EXPECT_EQ((u64)arc, 64ull, "an append after it is taken");
    TEST_EXPECT_EQ((u64)seen_app, 1ull, "and staged: the failed registration changed nothing");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "and the close reports nothing lost");
    TEST_EXPECT_EQ(budget, budget0, "the run's budget charge came back");
}

// A Loom registration refuses a priv whose flush the server refused: the
// ring's ops never read the latch, and a registered ref would make the ring's
// teardown the last close, whose report nobody sees. The latch keeps reporting
// through the sync paths and the last close, as after a metadata write.
void test_dev9p_wb_loom_register_keeps_the_latch(void) {
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 256; i++) chunk[i] = wb_pat(i);

    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 256, 0), 256ull, "stage");
    g_twrite_fail_ecode = 28;   // ENOSPC on the flush Twrite
    long fe0 = dev9p.fsync(f, 0);
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    spoor_ref(f);                                 // the table would adopt it
    int  rrc   = loom_register_handles(l, &f, &rt, 1);
    if (rrc != 0) spoor_clunk(f);
    bool empty = l->reg[0].spoor == NULL;
    loom_unref(l);
    int  why   = dev9p_loom_register(f);          // the refusal's own errno
    long we  = dev9p.write(f, chunk, 256, 256);
    long fe1 = dev9p.fsync(f, 0);
    int  crc = d9_close(f);
    wb_test_end(root);

    TEST_EXPECT_EQ((u64)(-fe0), 28ull, "the flush's ENOSPC is latched");
    TEST_EXPECT_EQ((u64)(s64)rrc, (u64)(s64)-28,
                   "the registration returns the latched ENOSPC");
    TEST_EXPECT_EQ((u64)(s64)why, (u64)(s64)-28, "its dev9p half returns the latched ENOSPC");
    TEST_ASSERT(empty, "and installs nothing");
    TEST_EXPECT_EQ((u64)(-we), 28ull, "a write after it still returns the latch");
    TEST_EXPECT_EQ((u64)(-fe1), 28ull, "and so does an fsync");
    TEST_EXPECT_EQ((u64)(s64)crc, (u64)(s64)-28, "and the last close");
}

// A caught note that interrupts a flush has its Twrite cancelled (flush(5)):
// EINTR, never applied. The run stays staged and nothing latches, so the next
// fsync sends it whole. The dev9p half is driven here: the call carries the mark,
// as every caught-note unwind leaves it (thread_caught_note_unwinds), and the
// flush meets -P9_E_INTR -- injected as a server Rlerror(EINTR), which the client
// returns as the same value. The client half (a Tflush answered first returns
// -P9_E_INTR with the mark kept) is 9p_client.note_flush_rflush_first_cancels and
// note_flush_direct_note_marks. The control, one variable away, is
// wb_server_eintr_latches: no mark.
void test_dev9p_wb_interrupted_flush_keeps_run(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 512; i++) chunk[i] = wb_pat(i);
    struct Thread *t = current_thread();
    TEST_ASSERT(t != NULL && !t->note_call_unwound, "a test thread's call has no mark");
    wb_wire_reset();
    g_twrite_pat_on = true;
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 256, 0), 256ull, "stage");
    g_twrite_fail_ecode = P9_E_INTR;
    t->note_call_unwound = true;        // what an unwind leaves, claim or no claim
    long fe0    = dev9p.fsync(f, 0);
    t->note_call_unwound = false;       // what the EL0-return tail clears
    u32  seen0  = g_twrite_seen;
    long fe1    = dev9p.fsync(f, 0);
    u32  seen1  = g_twrite_seen;
    u32  len1   = g_twrite_cap_len;
    u64  off1   = g_twrite_cap_off;
    long we     = dev9p.write(f, chunk + 256, 256, 256);
    int  crc    = d9_close(f);
    u32  seen2  = g_twrite_seen;
    bool pat_ok = g_twrite_pat_ok;
    wb_test_end(root);

    TEST_EXPECT_EQ((u64)(-fe0), (u64)P9_E_INTR, "the interrupted fsync returns EINTR");
    TEST_EXPECT_EQ((u64)seen0, 1ull, "its Twrite went out and was cancelled");
    TEST_EXPECT_EQ((u64)fe1, 0ull, "the retry succeeds: nothing latched");
    TEST_EXPECT_EQ((u64)seen1, 2ull, "the retry resends the run");
    TEST_EXPECT_EQ((u64)len1, 256ull, "all of it");
    TEST_EXPECT_EQ(off1, 0ull, "at its offset");
    TEST_EXPECT_EQ((u64)we, 256ull, "a later append stages");
    TEST_EXPECT_EQ((u64)seen2, 3ull, "the close flushes it");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "and returns 0");
    TEST_ASSERT(pat_ok, "every byte on the wire is the byte written");
}

// A server that answers a flush's Twrite with Rlerror(EINTR) has failed the
// write: with no mark the EINTR is the server's, not a cancellation, so it
// latches and drops the run like ENOSPC, and the last close reports it rather
// than handing the run to a closer and returning 0. It is reported as EIO (vote
// M28): an EINTR would invite a retry, which would find nothing held. A claim
// changes nothing: it is what a thread holds when that answer beats its flush,
// and client_run has taken the mark back by then.
static void wb_server_eintr_leg(u32 claim) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 256; i++) chunk[i] = wb_pat(i);
    struct Thread *t = current_thread();
    TEST_ASSERT(t != NULL && !t->note_call_unwound, "no mark");
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 256, 0), 256ull, "stage");
    g_twrite_fail_ecode = P9_E_INTR;
    t->note_claim = (u16)claim;
    long fe0  = dev9p.fsync(f, 0);
    t->note_claim = 0;
    long fe1  = dev9p.fsync(f, 0);
    u32  seen = g_twrite_seen;
    int  crc  = d9_close(f);
    u32  seen_close = g_twrite_seen;
    wb_test_end(root);

    TEST_EXPECT_EQ((u64)(-fe0), (u64)T_E_IO, "the fsync reports the server's EINTR as EIO");
    TEST_EXPECT_EQ((u64)(-fe1), (u64)T_E_IO, "and it latched: the next fsync returns it");
    TEST_EXPECT_EQ((u64)seen, 1ull, "nothing was resent");
    TEST_EXPECT_EQ((u64)seen_close, 1ull, "the close sends nothing: the run was dropped");
    TEST_EXPECT_EQ((u64)(s64)crc, (u64)(s64)-T_E_IO, "and the last close reports it");
}

void test_dev9p_wb_server_eintr_latches(void) {
    wb_server_eintr_leg(0u);
    wb_server_eintr_leg(1u);
}

// =============================================================================
// LARDER-DESIGN 12.6 (vote M23): on one client a file's held bytes are the
// client's. The holder is wbfile's create-born open (Rlcreate's qid.path 0x77);
// a peer is another open of the same file, which the path overrides make the
// walk and the Tlopen report as 0x77 too. Each test captures, tears down, then
// asserts.
// =============================================================================

#define M23_PATH 0x77u

// The wb scratch holding wb_pat over [0, 2048): a write of chunk + o at offset o
// puts the pattern's own bytes there, which g_twrite_pat_on checks.
static u8 *m23_chunk(void) {
    u8 *c = wb_scratch();
    if (c) for (u32 i = 0; i < 2048; i++) c[i] = wb_pat(i);
    return c;
}

static struct Spoor *m23_peer(struct Spoor *root, int omode) {
    struct Spoor *nc = spoor_clone(root);
    if (!nc) return NULL;
    const char *names[1] = { "wbfile" };
    g_twalk_path_ov  = M23_PATH;
    g_tlopen_path_ov = M23_PATH;
    struct Walkqid *w = dev9p.walk(root, nc, names, 1);
    if (!w || w->nqid != 1) {
        // Unbound, the clone shares root's priv: detach it, never clunk it.
        if (w) walkqid_free(w);
        nc->aux = NULL;
        spoor_unref(nc);
        return NULL;
    }
    walkqid_free(w);
    struct Spoor *o = dev9p.open(nc, omode);
    if (!o) spoor_clunk(nc);
    return o;
}

// Another create of wbfile: Rlcreate answers the same qid.path.
static struct Spoor *m23_create(struct Spoor *root) {
    struct Spoor *nc = spoor_clone(root);
    if (!nc) return NULL;
    struct Walkqid *w = dev9p.walk(root, nc, NULL, 0);
    if (!w) { nc->aux = NULL; spoor_unref(nc); return NULL; }
    walkqid_free(w);
    struct Spoor *f = dev9p.create(nc, "wbfile", 1 /*OWRITE*/, 0644u, 1000u);
    if (!f) spoor_clunk(nc);
    return f;
}

static bool m23_known(struct Spoor *f) {
    struct dev9p_priv *p = f ? dev9p_priv_of(f) : NULL;
    return p && p->wb_known;
}

static void m23_end(struct Spoor *root) {
    g_twalk_path_ov  = 0;
    g_tlopen_path_ov = 0;
    g_wga_path_base  = 0x20;
    wb_test_end(root);
}

// A peer's open lands the holder's run before its Tlopen, and the holder goes
// on staging: an open only observes.
void test_dev9p_m23_peer_open_lands_the_run(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    u32 hb = dev9p_wb_holders();
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u32 holders1 = dev9p_wb_holders();
    wb_wire_reset();
    g_twrite_pat_on = true;
    u64 hf0   = dev9p_wb_holder_flushes();
    long w0   = dev9p.write(f, chunk, 300, 0);
    u32 seen0 = g_twrite_seen;
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    u32 seen1 = g_twrite_seen;
    u32 len1  = g_twrite_cap_len;
    u64 off1  = g_twrite_cap_off;
    u32 wseq1 = g_twrite_last_seq;
    u32 lseq1 = g_tlopen_last_seq;
    u64 hf1   = dev9p_wb_holder_flushes();
    long w1   = dev9p.write(f, chunk + 300, 100, 300);
    u32 seen2 = g_twrite_seen;
    bool known = m23_known(f);
    int occ   = o ? d9_close(o) : -1;
    int fcc   = d9_close(f);
    u32 seen3 = g_twrite_seen;
    u32 len3  = g_twrite_cap_len;
    u64 off3  = g_twrite_cap_off;
    bool pat  = g_twrite_pat_ok;
    u32 holders3 = dev9p_wb_holders();
    m23_end(root);

    TEST_EXPECT_EQ((u64)holders1, (u64)hb + 1ull, "the create-born open is the file's holder");
    TEST_EXPECT_EQ((u64)w0, 300ull, "the holder's write is taken");
    TEST_EXPECT_EQ((u64)seen0, 0ull, "and held");
    TEST_ASSERT(o != NULL, "a peer opens the file");
    TEST_EXPECT_EQ((u64)seen1, 1ull, "the peer's open landed the held run");
    TEST_EXPECT_EQ((u64)len1, 300ull, "all of it");
    TEST_EXPECT_EQ(off1, 0ull, "at its offset");
    TEST_ASSERT(wseq1 != 0 && wseq1 < lseq1, "before the peer's Tlopen");
    TEST_EXPECT_EQ(hf1, hf0 + 1, "one holder flush");
    TEST_EXPECT_EQ((u64)w1, 100ull, "the holder writes on");
    TEST_EXPECT_EQ((u64)seen2, 1ull, "and stages: an open only observes");
    TEST_ASSERT(known, "the holder's anchor stands");
    TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the peer closes");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder closes");
    TEST_EXPECT_EQ((u64)seen3, 2ull, "its close flushes the second run");
    TEST_EXPECT_EQ((u64)len3, 100ull, "the 100 bytes");
    TEST_EXPECT_EQ(off3, 300ull, "after the first run");
    TEST_ASSERT(pat, "every byte on the wire is the byte written");
    TEST_EXPECT_EQ((u64)holders3, (u64)hb, "the holder left the registry at its close");
}

// A read, an fstat and an fsync through a peer each land the holder's run
// first; the holder stages again between them.
void test_dev9p_m23_peer_read_fstat_fsync_land_the_run(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    wb_wire_reset();
    g_twrite_pat_on = true;
    u8 rb[64];
    long w0   = dev9p.write(f, chunk, 256, 0);
    u32 seen0 = g_twrite_seen;
    long r    = o ? dev9p.read(o, rb, sizeof(rb), 0) : -1;
    u32 seen1 = g_twrite_seen;
    u32 len1  = g_twrite_cap_len;
    u32 wseq1 = g_twrite_last_seq;
    u32 rseq1 = g_tread_last_seq;
    long w1   = dev9p.write(f, chunk + 256, 256, 256);
    u32 seen2 = g_twrite_seen;
    struct t_stat st;
    int sr    = o ? dev9p.stat_native(o, &st) : -1;
    u32 seen3 = g_twrite_seen;
    u64 off3  = g_twrite_cap_off;
    long w2   = dev9p.write(f, chunk + 512, 256, 512);
    u32 seen4 = g_twrite_seen;
    int fr    = o ? dev9p.fsync(o, 0) : -1;
    u32 seen5 = g_twrite_seen;
    u64 off5  = g_twrite_cap_off;
    u32 wseq5 = g_twrite_last_seq;
    u32 fseq5 = g_tfsync_last_seq;
    bool known = m23_known(f);
    int occ   = o ? d9_close(o) : -1;
    int fcc   = d9_close(f);
    bool pat  = g_twrite_pat_ok;
    m23_end(root);

    TEST_ASSERT(o != NULL, "a peer opened before the holder wrote");
    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is taken");
    TEST_EXPECT_EQ((u64)seen0, 0ull, "and held");
    TEST_ASSERT(r > 0, "the peer's read returns bytes");
    TEST_EXPECT_EQ((u64)seen1, 1ull, "the peer's read landed the run");
    TEST_EXPECT_EQ((u64)len1, 256ull, "all of it");
    TEST_ASSERT(rseq1 == 0 || wseq1 < rseq1, "before any Tread of its own");
    TEST_EXPECT_EQ((u64)w1, 256ull, "the holder writes on");
    TEST_EXPECT_EQ((u64)seen2, 1ull, "and stages: a read only observes");
    TEST_EXPECT_EQ((u64)(s64)sr, 0ull, "the peer's fstat succeeds");
    TEST_EXPECT_EQ((u64)seen3, 2ull, "after landing the second run");
    TEST_EXPECT_EQ(off3, 256ull, "the run at 256");
    TEST_EXPECT_EQ((u64)w2, 256ull, "the holder writes on");
    TEST_EXPECT_EQ((u64)seen4, 2ull, "and stages: an fstat only observes");
    TEST_EXPECT_EQ((u64)(s64)fr, 0ull, "the peer's fsync succeeds");
    TEST_EXPECT_EQ((u64)seen5, 3ull, "after landing the third run");
    TEST_EXPECT_EQ(off5, 512ull, "the run at 512");
    TEST_ASSERT(wseq5 < fseq5, "before the peer's Tfsync");
    TEST_ASSERT(known, "the holder's anchor stands");
    TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the peer closes");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder closes, nothing lost");
    TEST_ASSERT(pat, "every byte on the wire is the byte written");
}

// A stat by name of a held file lands the run, then asks the server again:
// from the wire (the leaf came back held), from the Larder (a cached leaf is
// older than the run), and in the bind form (the bound fid is given back).
void test_dev9p_m23_stat_by_name_lands_and_asks_again(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    g_wga_path_base = M23_PATH;
    const char  *names[1] = { "wbfile" };
    const size_t lens[1]  = { 6 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    wb_wire_reset();
    g_wga_seen = 0;

    // The wire arm: create dropped wbfile's dentry, so the walk asks.
    long w0   = dev9p.write(f, chunk, 256, 0);
    struct Walkqid *q1 = dev9p.walk_attrs(root, NULL, names, lens, 1, sts);
    bool q1ok = q1 && q1->nqid == 1 && sts[0].qid_path == M23_PATH;
    if (q1) walkqid_free(q1);
    u32 wga1  = g_wga_seen;
    u32 seen1 = g_twrite_seen;
    u32 wseq1 = g_twrite_last_seq;
    u32 gseq1 = g_wga_last_seq;

    // The Larder arm: the second ask installed the leaf; a new run is older.
    long w1   = dev9p.write(f, chunk + 256, 256, 256);
    u32 seen2 = g_twrite_seen;
    for (u32 i = 0; i < DEV_WALK_ATTRS_MAX; i++) sts[i] = (struct t_stat){0};
    struct Walkqid *q2 = dev9p.walk_attrs(root, NULL, names, lens, 1, sts);
    bool q2ok = q2 && q2->nqid == 1 && sts[0].qid_path == M23_PATH;
    if (q2) walkqid_free(q2);
    u32 wga2  = g_wga_seen;
    u32 seen3 = g_twrite_seen;
    u32 wseq3 = g_twrite_last_seq;
    u32 gseq3 = g_wga_last_seq;

    // The bind form.
    long w2   = dev9p.write(f, chunk + 512, 256, 512);
    struct Spoor *nc = spoor_clone(root);
    g_clunk_seen   = 0;
    g_clunk_fid_n  = 0;
    g_wga_newfid_n = 0;
    struct Walkqid *q3 = nc ? dev9p.walk_attrs(root, nc, names, lens, 1, sts) : NULL;
    u32 clk    = g_clunk_seen;
    u32 clkseq = g_clunk_last_seq;
    u32 clkfid = g_clunk_fid_n ? g_clunk_fids[0] : 0xffffffffu;
    u32 bound1 = g_wga_newfid_n ? g_wga_newfids[0] : 0xfffffffeu;
    bool q3ok  = q3 && q3->nqid == 1 && q3->spoor == nc && nc->qid.path == M23_PATH;
    bool bound = q3 && q3->spoor == nc;
    if (q3) walkqid_free(q3);
    if (nc && bound) spoor_clunk(nc);
    else if (nc) { nc->aux = NULL; spoor_unref(nc); }   // unbound: it shares root's priv
    u32 wga3  = g_wga_seen;
    u32 seen4 = g_twrite_seen;
    u32 wseq4 = g_twrite_last_seq;
    u32 gseq4 = g_wga_last_seq;
    bool known = m23_known(f);
    int fcc   = d9_close(f);
    m23_end(root);

    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_ASSERT(q1ok, "the stat by name reaches the file");
    TEST_EXPECT_EQ((u64)seen1, 1ull, "and landed the run");
    TEST_EXPECT_EQ((u64)wga1, 2ull, "then asked again");
    TEST_ASSERT(wseq1 < gseq1, "after the run landed");
    TEST_EXPECT_EQ((u64)w1, 256ull, "the holder writes on");
    TEST_EXPECT_EQ((u64)seen2, 1ull, "and stages: a stat only observes");
    TEST_ASSERT(q2ok, "a stat with the leaf cached reaches the file");
    TEST_EXPECT_EQ((u64)seen3, 2ull, "and landed the second run");
    TEST_EXPECT_EQ((u64)wga2, 3ull, "then asked the server, not the Larder");
    TEST_ASSERT(wseq3 < gseq3, "after the run landed");
    TEST_EXPECT_EQ((u64)w2, 256ull, "the holder writes on");
    TEST_ASSERT(q3ok, "the bind form binds the file");
    TEST_EXPECT_EQ((u64)seen4, 3ull, "and landed the third run");
    TEST_EXPECT_EQ((u64)wga3, 5ull, "then gave back the fid it bound and walked again");
    TEST_EXPECT_EQ((u64)clk, 1ull, "the bind form gave back the fid it bound first");
    TEST_EXPECT_EQ((u64)clkfid, (u64)bound1, "that fid, not another");
    TEST_ASSERT(clkseq < gseq4, "before it walked again");
    TEST_ASSERT(wseq4 < gseq4, "after the run landed");
    TEST_ASSERT(known, "the holder's anchor stands");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder closes, nothing lost");
}

// A run that lands between a stat by name's answer and its look for a holder: the look
// finds nothing held, and the answer is from before. It asks again, as it does behind a
// run it landed itself. The control: nothing landed, and one ask is enough.
static void m23_run_lands(void *arg) { run_lands((struct dev9p_priv *)arg, false); }

void test_dev9p_m23_stat_by_name_while_the_run_lands(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct dev9p_priv *fp = dev9p_priv_of(f);
    g_wga_path_base = M23_PATH;
    const char  *names[1] = { "wbfile" };
    const size_t lens[1]  = { 6 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    u32  asks[4] = {0}, left[4] = {0};
    long held[4] = {0};
    bool ok[4] = {0}, armed[4] = {0};
    wb_wire_reset();
    // 0: the wire's answer. 1: the Larder's, which 0's second ask filled. 2: the bind
    // form's. 3: the Larder's again, with nothing held.
    for (u32 i = 0; i < 4; i++) {
        u64 at  = 256u * i;
        held[i] = i < 3 ? dev9p.write(f, chunk + at, 256, (s64)at) : 256;
        if (i < 3) dev9p_wb_test_window(DEV9P_WINDOW_LOOK, m23_run_lands, fp);
        struct Spoor *nc = i == 2 ? spoor_clone(root) : NULL;
        u32 w0 = g_wga_seen;
        struct Walkqid *q = dev9p.walk_attrs(root, nc, names, lens, 1, sts);
        asks[i]  = g_wga_seen - w0;
        ok[i]    = q && q->nqid == 1 && sts[0].qid_path == M23_PATH;
        armed[i] = dev9p_wb_test_release_knobs() != 0;
        left[i]  = fp->wb_len;
        bool bound = nc && q && q->spoor == nc;
        if (q) walkqid_free(q);
        if (bound) spoor_clunk(nc);
        else if (nc) { nc->aux = NULL; spoor_unref(nc); }   // unbound: it shares root's priv
    }
    u32 seen = g_twrite_seen;
    int fcc  = d9_close(f);
    m23_end(root);

    for (u32 i = 0; i < 4; i++) {
        TEST_EXPECT_EQ((u64)held[i], 256ull, "the holder's write is held");
        TEST_ASSERT(ok[i], "the stat by name reaches the file");
        TEST_ASSERT(!armed[i], "premise: the run landed before the look");
        TEST_EXPECT_EQ((u64)left[i], 0ull, "so nothing is held behind it");
    }
    TEST_EXPECT_EQ((u64)asks[0], 2ull, "the wire's answer is from before: asked again");
    TEST_EXPECT_EQ((u64)asks[1], 1ull, "and the Larder's: the server is asked");
    TEST_EXPECT_EQ((u64)asks[2], 2ull, "and the bind form's");
    TEST_EXPECT_EQ((u64)asks[3], 0ull, "CONTROL: with nothing landed the Larder's answer stands");
    TEST_EXPECT_EQ((u64)seen, 0ull, "no leg sent anything");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder closes");
}

// A write through a peer lands the holder's older run first, then goes through;
// the holder stops staging, so its next write goes through too.
void test_dev9p_m23_peer_write_lands_the_run_first(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Spoor *o = m23_peer(root, 1 /*OWRITE*/);
    struct dev9p_priv *op = o ? dev9p_priv_of(o) : NULL;
    bool peer_elig = op && op->wb_eligible;
    wb_wire_reset();
    g_twrite_pat_on = true;
    long w0   = dev9p.write(f, chunk, 256, 0);
    u32 seen0 = g_twrite_seen;
    long pw   = o ? dev9p.write(o, chunk + 1000, 16, 1000) : -1;
    u32 seen1 = g_twrite_seen;
    u64 log0  = g_twrite_off_log[0];
    u64 log1  = g_twrite_off_log[1];
    bool known = m23_known(f);
    long w1   = dev9p.write(f, chunk + 256, 64, 256);
    u32 seen2 = g_twrite_seen;
    u64 log2  = g_twrite_off_log[2];
    int occ   = o ? d9_close(o) : -1;
    int fcc   = d9_close(f);
    u32 seen3 = g_twrite_seen;
    bool pat  = g_twrite_pat_ok;
    m23_end(root);

    TEST_ASSERT(o != NULL, "a peer opened for writing");
    TEST_ASSERT(!peer_elig, "it does not stage: not create- or OTRUNC-born");
    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)seen0, 0ull, "nothing on the wire");
    TEST_EXPECT_EQ((u64)pw, 16ull, "the peer's write is taken");
    TEST_EXPECT_EQ((u64)seen1, 2ull, "two Twrites");
    TEST_EXPECT_EQ(log0, 0ull, "the holder's older run first");
    TEST_EXPECT_EQ(log1, 1000ull, "then the peer's");
    TEST_ASSERT(!known, "the holder's anchor dropped");
    TEST_EXPECT_EQ((u64)w1, 64ull, "the holder's next write is taken");
    TEST_EXPECT_EQ((u64)seen2, 3ull, "and goes through");
    TEST_EXPECT_EQ(log2, 256ull, "at its offset");
    TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the peer closes");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder closes");
    TEST_EXPECT_EQ((u64)seen3, 3ull, "with nothing left to flush");
    TEST_ASSERT(pat, "every byte on the wire is the byte written");
}

// A peer's write to a file whose holder holds nothing sends nothing for the
// holder, and still stops it staging: the holder's anchor is no longer the
// file's end.
void test_dev9p_m23_peer_write_stops_an_idle_holder(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Spoor *o = m23_peer(root, 1 /*OWRITE*/);
    wb_wire_reset();
    g_twrite_pat_on = true;
    long w0   = dev9p.write(f, chunk, 256, 0);
    int  fr   = dev9p.fsync(f, 0);
    bool known0 = m23_known(f);
    u32 seen0 = g_twrite_seen;
    long pw   = o ? dev9p.write(o, chunk + 256, 16, 256) : -1;
    u32 seen1 = g_twrite_seen;
    bool known1 = m23_known(f);
    long w1   = dev9p.write(f, chunk + 256, 64, 256);   // an append at its stale anchor
    u32 seen2 = g_twrite_seen;
    u64 log2  = g_twrite_off_log[2];
    int occ   = o ? d9_close(o) : -1;
    int fcc   = d9_close(f);
    bool pat  = g_twrite_pat_ok;
    m23_end(root);

    TEST_ASSERT(o != NULL, "a peer opened for writing");
    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is taken");
    TEST_EXPECT_EQ((u64)(s64)fr, 0ull, "and its fsync lands it");
    TEST_ASSERT(known0, "the holder's anchor stands, nothing held");
    TEST_EXPECT_EQ((u64)seen0, 1ull, "one Twrite so far");
    TEST_EXPECT_EQ((u64)pw, 16ull, "the peer's write is taken");
    TEST_EXPECT_EQ((u64)seen1, 2ull, "and goes through alone");
    TEST_ASSERT(!known1, "the idle holder's anchor dropped");
    TEST_EXPECT_EQ((u64)w1, 64ull, "the holder's next write is taken");
    TEST_EXPECT_EQ((u64)seen2, 3ull, "and goes through, not staged at the old end");
    TEST_EXPECT_EQ(log2, 256ull, "at its offset");
    TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the peer closes");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder closes");
    TEST_ASSERT(pat, "every byte on the wire is the byte written");
}

// A truncating open, a wstat and a Loom registration through a peer each land
// the holder's run and stop it staging. The truncating open does not become a
// second holder. A registered ring writes, so its peer is opened for writing.
static void m23_changing_leg(int leg) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    u32 hb = dev9p_wb_holders();
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Spoor *o = leg == 0 ? NULL : m23_peer(root, leg == 2 ? 2 /*ORDWR*/ : 0 /*OREAD*/);
    wb_wire_reset();
    g_twrite_pat_on = true;
    long w0   = dev9p.write(f, chunk, 256, 0);
    u32 seen0 = g_twrite_seen;
    int lr    = -1;
    u32 opseq = 0;
    if (leg == 0) {
        o  = m23_peer(root, 1 | 0x10 /*OWRITE|OTRUNC*/);
        lr = o ? 0 : -1;
        opseq = g_tlopen_last_seq;
    } else if (leg == 1 && o) {
        lr = dev9p.wstat_native(o, T_WSTAT_MODE, 0600u, 0, 0, 0, NULL);
        opseq = g_tsetattr_last_seq;
    } else if (leg == 2 && o) {
        lr = dev9p_loom_register(o);
        opseq = 0xffffffffu;
    }
    u32 seen1 = g_twrite_seen;
    u32 len1  = g_twrite_cap_len;
    u32 wseq1 = g_twrite_last_seq;
    bool known = m23_known(f);
    struct dev9p_priv *op = o ? dev9p_priv_of(o) : NULL;
    bool peer_elig = op && op->wb_eligible;
    u32 holders1 = dev9p_wb_holders();
    u8  probe[16];
    u64 ps0 = 0;
    u32 pg  = larder_page_serve(&fx_client()->larder, M23_PATH, 0, 0, sizeof(probe), 0,
                                probe, &ps0);
    long w1   = dev9p.write(f, chunk + 256, 64, 256);
    u32 seen2 = g_twrite_seen;
    int occ   = o ? d9_close(o) : -1;
    int fcc   = d9_close(f);
    u32 holders2 = dev9p_wb_holders();
    bool pat  = g_twrite_pat_ok;
    m23_end(root);

    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)seen0, 0ull, "nothing on the wire");
    TEST_EXPECT_EQ((u64)(s64)lr, 0ull, "the peer's change succeeds");
    TEST_EXPECT_EQ((u64)seen1, 1ull, "after landing the held run");
    TEST_EXPECT_EQ((u64)len1, 256ull, "all of it");
    TEST_ASSERT(opseq == 0xffffffffu || wseq1 < opseq, "before the peer's own op");
    TEST_ASSERT(!known, "the holder's anchor dropped");
    TEST_ASSERT(!peer_elig, "the peer does not stage");
    if (leg == 1) {
        TEST_ASSERT(pg > 0, "a mode change keeps the pages the leg's flush installed (control)");
    }
    if (leg == 2) {
        TEST_EXPECT_EQ((u64)pg, 0ull, "a registration drops the holder's own pages");
    }
    TEST_EXPECT_EQ((u64)holders1, (u64)hb + 1ull, "one holder still");
    TEST_EXPECT_EQ((u64)w1, 64ull, "the holder's next write is taken");
    TEST_EXPECT_EQ((u64)seen2, 2ull, "and goes through");
    TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the peer closes");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder closes");
    TEST_EXPECT_EQ((u64)holders2, (u64)hb, "and leaves the registry");
    TEST_ASSERT(pat, "every byte on the wire is the byte written");
}

void test_dev9p_m23_truncating_open_changes_the_file(void)   { m23_changing_leg(0); }
void test_dev9p_m23_wstat_changes_the_file(void)             { m23_changing_leg(1); }
void test_dev9p_m23_loom_registration_changes_the_file(void) { m23_changing_leg(2); }

// One holder per client and file: a second create-born open of the same qid
// writes through, and once the holder has closed, a new one holds.
void test_dev9p_m23_one_holder_per_file(void) {
    u32 hb = dev9p_wb_holders();
    struct Spoor *root = NULL;
    struct Spoor *f1 = wb_make_created(&root);
    TEST_ASSERT(f1 != NULL, "create");
    struct dev9p_priv *p1 = dev9p_priv_of(f1);
    bool e1 = p1 && p1->wb_eligible;
    struct Spoor *f2 = m23_create(root);
    struct dev9p_priv *p2 = f2 ? dev9p_priv_of(f2) : NULL;
    bool e2 = p2 && p2->wb_eligible;
    u32 holders12 = dev9p_wb_holders();
    int c2 = f2 ? d9_close(f2) : -1;
    int c1 = d9_close(f1);
    u32 holders0 = dev9p_wb_holders();
    struct Spoor *f3 = m23_create(root);
    struct dev9p_priv *p3 = f3 ? dev9p_priv_of(f3) : NULL;
    bool e3 = p3 && p3->wb_eligible;
    u32 holders3 = dev9p_wb_holders();
    int c3 = f3 ? d9_close(f3) : -1;
    u32 holders_end = dev9p_wb_holders();
    m23_end(root);

    TEST_ASSERT(e1, "the first create-born open holds");
    TEST_ASSERT(f2 != NULL, "a second create of the file");
    TEST_ASSERT(!e2, "does not stage: the file has a holder");
    TEST_EXPECT_EQ((u64)holders12, (u64)hb + 1ull, "one holder");
    TEST_EXPECT_EQ((u64)(s64)c2, 0ull, "the second closes");
    TEST_EXPECT_EQ((u64)(s64)c1, 0ull, "the holder closes");
    TEST_EXPECT_EQ((u64)holders0, (u64)hb, "and leaves the registry");
    TEST_ASSERT(f3 != NULL, "a third create");
    TEST_ASSERT(e3, "holds: the file had none");
    TEST_EXPECT_EQ((u64)holders3, (u64)hb + 1ull, "one holder");
    TEST_EXPECT_EQ((u64)(s64)c3, 0ull, "it closes");
    TEST_EXPECT_EQ((u64)holders_end, (u64)hb, "and leaves");
}

// A flush a peer's leg runs that the server refuses latches on the holder, as
// every refused flush does: the peer's fstat goes on, and the holder's next
// write, fsync and last close report the loss.
void test_dev9p_m23_leg_flush_failure_latches_on_the_holder(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    wb_wire_reset();
    long w0  = dev9p.write(f, chunk, 256, 0);
    g_twrite_fail_ecode = 28;   // ENOSPC
    struct t_stat st;
    int sr   = o ? dev9p.stat_native(o, &st) : -1;
    u32 seen = g_twrite_seen;
    long we  = dev9p.write(f, chunk + 256, 256, 256);
    int fe   = dev9p.fsync(f, 0);
    int occ  = o ? d9_close(o) : -1;
    int fcc  = d9_close(f);
    m23_end(root);

    TEST_ASSERT(o != NULL, "a peer");
    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)(s64)sr, 0ull, "the peer's fstat goes on");
    TEST_EXPECT_EQ((u64)seen, 1ull, "after the refused flush");
    TEST_EXPECT_EQ((u64)(-we), 28ull, "the holder's next write reports the loss");
    TEST_EXPECT_EQ((u64)(s64)(-fe), 28ull, "and its fsync");
    TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the peer's close has nothing to report");
    TEST_EXPECT_EQ((u64)(s64)fcc, (u64)(s64)-28, "the holder's last close reports it");
}

// A leg whose flush a caught note cancels returns EINTR and keeps the run, and
// so does one a death ends (EIO): the operation did not happen. The next peer
// read lands the run whole.
static struct test_dying g_m23_thread;
static struct Spoor     *g_m23_spoor;
static long              g_m23_rc;

static void m23_dying_read(void *arg) {
    (void)arg;
    u8 rb[16];
    g_m23_rc = dev9p.read(g_m23_spoor, rb, sizeof(rb), 0);
}

void test_dev9p_m23_interrupted_leg_keeps_the_run(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Thread *t = current_thread();
    TEST_ASSERT(t != NULL && !t->note_call_unwound, "a test thread's call has no mark");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    wb_wire_reset();
    g_twrite_pat_on = true;
    u8 rb[16];
    long w0  = dev9p.write(f, chunk, 256, 0);
    g_twrite_fail_ecode = P9_E_INTR;
    t->note_call_unwound = true;        // what an unwind leaves
    long r0  = o ? dev9p.read(o, rb, sizeof(rb), 0) : 0;
    t->note_call_unwound = false;       // what the EL0-return tail clears
    u32 seen0 = g_twrite_seen;
    struct dev9p_priv *fp = dev9p_priv_of(f);
    u32 kept0 = fp ? fp->wb_len : 0;
    g_m23_spoor = o;
    g_m23_rc    = 0;
    bool started = o && test_dying_start(&g_m23_thread, m23_dying_read, NULL,
                                         /*dead_now=*/true);
    if (started) {
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_m23_thread));
        if (test_dying_done(&g_m23_thread)) test_dying_reap(&g_m23_thread);
    }
    bool settled = !g_m23_thread.proc;          // a reader still running keeps o, f and the client
    u32 seen1 = g_twrite_seen;
    u32 kept1 = fp ? fp->wb_len : 0;
    long r2   = o && settled ? dev9p.read(o, rb, sizeof(rb), 0) : -1;
    u32 seen2 = g_twrite_seen;
    u32 len2  = g_twrite_cap_len;
    int occ   = o && settled ? d9_close(o) : -1;
    int fcc   = settled ? d9_close(f) : -1;
    bool pat  = g_twrite_pat_ok;
    if (settled) m23_end(root);

    TEST_ASSERT(o != NULL, "a peer");
    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)(-r0), (u64)T_E_INTR, "the interrupted read returns EINTR");
    TEST_EXPECT_EQ((u64)seen0, 1ull, "its flush's Twrite went out and was cancelled");
    TEST_EXPECT_EQ((u64)kept0, 256ull, "the run stays held");
    TEST_ASSERT(started, "a dying peer thread");
    TEST_EXPECT_EQ((u64)(-g_m23_rc), (u64)T_E_IO, "its read returns EIO");
    TEST_EXPECT_EQ((u64)seen1, 1ull, "a death sends nothing");
    TEST_EXPECT_EQ((u64)kept1, 256ull, "and the run stays held");
    TEST_ASSERT(r2 > 0, "the next read returns bytes");
    TEST_EXPECT_EQ((u64)seen2, 2ull, "after landing the run");
    TEST_EXPECT_EQ((u64)len2, 256ull, "whole");
    TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the peer closes");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder closes, nothing lost");
    TEST_ASSERT(pat, "every byte on the wire is the byte written");
}

// Prime the hint (the leaf's dentry and attr) and its pages, as
// test_dev9p_cached_open_loose does, with nothing held yet.
static bool m23_prime(struct Spoor *root, const char **names, const size_t *lens,
                      struct t_stat *sts) {
    struct larder *l = &fx_client()->larder;
    struct Spoor *pn = spoor_clone(root);
    struct Walkqid *pw = pn ? dev9p.walk_attrs(root, pn, names, lens, 1, sts) : NULL;
    bool primed = pw && pw->spoor == pn;
    if (pw) walkqid_free(pw);
    if (pn && primed) spoor_clunk(pn);
    else if (pn) { pn->aux = NULL; spoor_unref(pn); }   // unbound: it shares root's priv
    (void)p9_client_reader_pump_ready(fx_client());
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 3 + 1);
    larder_page_install(l, larder_gen_snapshot(l), M23_PATH, 0, 0, data,
                        (u32)sizeof(data));
    return primed;
}

// A held leaf is not opened from the cached hint: the open lands the run and
// takes the normal path.
void test_dev9p_m23_cached_open_of_a_held_file_falls_back(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct larder *l = &fx_client()->larder;
    g_wga_path_base = M23_PATH;
    const char *names[1] = { "wbfile" };
    size_t lens[1] = { 6 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    bool primed = m23_prime(root, names, lens, sts);
    // Control: with nothing held the hint serves.
    struct Spoor *co0 = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    bool served0 = co0 != NULL;
    if (co0) spoor_clunk(co0);
    wb_wire_reset();
    long w0   = dev9p.write(f, chunk, 256, 0);
    u32 seen0 = g_twrite_seen;
    struct Spoor *co1 = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    bool served1 = co1 != NULL;
    if (co1) spoor_clunk(co1);
    u32 seen1 = g_twrite_seen;
    u32 len1  = g_twrite_cap_len;
    int fcc   = d9_close(f);
    larder_destroy(l);
    m23_end(root);

    TEST_ASSERT(primed, "the hint is primed");
    TEST_ASSERT(served0, "with nothing held the cached open serves (control)");
    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)seen0, 0ull, "nothing on the wire");
    TEST_ASSERT(!served1, "a held file takes the normal path");
    TEST_EXPECT_EQ((u64)seen1, 1ull, "after landing the run");
    TEST_EXPECT_EQ((u64)len1, 256ull, "all of it");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder closes, nothing lost");
}

// A caught note that cancels a cached open's leg flush fails the open with
// EINTR (dev_walk_failed), as the leg of every other open does: the resolver
// must not take the normal path and open the file with its run still held. The
// control, one variable away, is the test above: no mark, and the open falls
// back after the flush lands.
void test_dev9p_m23_cached_open_interrupted_fails(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Thread *t = current_thread();
    TEST_ASSERT(t != NULL && !t->note_call_unwound, "a test thread's call has no mark");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct larder *l = &fx_client()->larder;
    g_wga_path_base = M23_PATH;
    const char *names[1] = { "wbfile" };
    size_t lens[1] = { 6 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    bool primed = m23_prime(root, names, lens, sts);
    wb_wire_reset();
    long w0 = dev9p.write(f, chunk, 256, 0);
    t->walk_errno = 0;
    g_twrite_fail_ecode = P9_E_INTR;
    t->note_call_unwound = true;        // what an unwind leaves
    struct Spoor *co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    t->note_call_unwound = false;       // what the EL0-return tail clears
    u16 werr = t->walk_errno;
    t->walk_errno = 0;
    bool served = co != NULL;
    if (co) spoor_clunk(co);
    u32 seen0 = g_twrite_seen;
    struct dev9p_priv *fp = dev9p_priv_of(f);
    u32 kept = fp ? fp->wb_len : 0;
    int fcc   = d9_close(f);
    u32 seen1 = g_twrite_seen;
    u32 len1  = g_twrite_cap_len;
    larder_destroy(l);
    m23_end(root);

    TEST_ASSERT(primed, "the hint is primed");
    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_ASSERT(!served, "an interrupted cached open opens nothing");
    TEST_EXPECT_EQ((u64)werr, (u64)T_E_INTR, "and fails the open EINTR, not by the normal path");
    TEST_EXPECT_EQ((u64)seen0, 1ull, "its flush's Twrite went out and was cancelled");
    TEST_EXPECT_EQ((u64)kept, 256ull, "the run stays held");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder's close lands it");
    TEST_EXPECT_EQ((u64)seen1, 2ull, "with one more Twrite");
    TEST_EXPECT_EQ((u64)len1, 256ull, "all of it");
}

// A server that answers a leg's flush Rlerror(EINTR) has refused the run: with
// no mark the EINTR is the server's, not a cancellation. The leg returns as for
// any refusal, so the peer's fstat goes on, and the holder's latch holds EIO
// (vote M28) for its next write and its last close. The control, one variable
// away, is m23_interrupted_leg_keeps_the_run: the mark.
void test_dev9p_m23_server_eintr_is_a_refusal(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Thread *t = current_thread();
    TEST_ASSERT(t != NULL && !t->note_call_unwound, "a test thread's call has no mark");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    wb_wire_reset();
    long w0 = dev9p.write(f, chunk, 256, 0);
    g_twrite_fail_ecode = P9_E_INTR;
    struct t_stat st;
    int sr   = o ? dev9p.stat_native(o, &st) : -1;
    u32 seen = g_twrite_seen;
    struct dev9p_priv *fp = dev9p_priv_of(f);
    u32 kept = fp ? fp->wb_len : 1;
    u32 err  = fp ? (u32)fp->wb_err : 0;
    long we  = dev9p.write(f, chunk + 256, 256, 256);
    int occ  = o ? d9_close(o) : -1;
    int fcc  = d9_close(f);
    m23_end(root);

    TEST_ASSERT(o != NULL, "a peer");
    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)(s64)sr, 0ull, "the peer's fstat goes on");
    TEST_EXPECT_EQ((u64)seen, 1ull, "after the refused flush");
    TEST_EXPECT_EQ((u64)kept, 0ull, "which dropped the run");
    TEST_EXPECT_EQ((u64)err, (u64)T_E_IO, "and latched the server's EINTR on the holder as EIO");
    TEST_EXPECT_EQ((u64)(-we), (u64)T_E_IO, "the holder's next write reports it");
    TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the peer's close has nothing to report");
    TEST_EXPECT_EQ((u64)(s64)fcc, (u64)(s64)-T_E_IO, "the holder's last close reports it");
}

// A leg waiting out a run on its way to a closer sleeps between looks on every
// thread, a death-reachable one included, which a yield would spin for as long
// as the closer holds the run. A test entry with no holder stands for the
// closer job's.
static int m23_never(void *arg) { (void)arg; return 0; }

void test_dev9p_m23_leg_wait_sleeps(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    int fc = d9_close(f);               // the file has no holder now
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    wb_wire_reset();
    u64 w0 = dev9p_wb_leg_waits();
    u64 s0 = dev9p_wb_leg_sleeps();
    u64 t0 = timer_now_ns();
    dev9p_wb_test_job(fx_client(), M23_PATH, true);
    g_m23_spoor = o;
    g_m23_rc    = 0;
    bool started = o && test_dying_start(&g_m23_thread, m23_dying_read, NULL,
                                         /*dead_now=*/false);
    struct Rendez r;
    rendez_init(&r);
    if (started) (void)tsleep(&r, m23_never, NULL, timer_now_ns() + 50000000ull);
    u64 w1 = dev9p_wb_leg_waits();
    // Seven sleeps that double from 1 ms, then one in 64 ms, for the time that went by.
    u64 most = 8 + (timer_now_ns() - t0) / 64000000ull;
    bool done_early = started && test_dying_done(&g_m23_thread);
    dev9p_wb_test_job(fx_client(), M23_PATH, false);
    bool done = false;
    if (started) {
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_m23_thread));
        done = test_dying_done(&g_m23_thread);
        // Never tear the fixture down under a live reader: a kill ends its wait.
        if (!done) test_dying_kill(&g_m23_thread);
        TEST_YIELD_UNTIL(test_dying_done(&g_m23_thread));
        test_dying_reap(&g_m23_thread);
    }
    u64 w2 = dev9p_wb_leg_waits();
    u64 s2 = dev9p_wb_leg_sleeps();
    int occ = o ? d9_close(o) : -1;
    m23_end(root);

    TEST_EXPECT_EQ((u64)(s64)fc, 0ull, "the holder closes and leaves the registry");
    TEST_ASSERT(o != NULL, "a peer");
    TEST_ASSERT(started, "a death-reachable peer thread");
    TEST_ASSERT(w1 - w0 >= 1, "its read waits for the run");
    TEST_ASSERT(w1 - w0 <= most, "sleeping between looks: a yield looks thousands of times in 50 ms");
    TEST_ASSERT(!done_early, "and does not read meanwhile");
    TEST_ASSERT(done, "it reads once the run is gone");
    TEST_EXPECT_EQ(s2 - s0, w2 - w0, "every look slept");
    TEST_ASSERT(g_m23_rc > 0, "and the read returns bytes");
    TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the peer closes");
}

// =============================================================================
// Votes M24, M24a, M25 (LARDER-DESIGN 12.6, 13): a change pins the file from its
// leg until its wire operation and its drops are done, found holder or not, the
// holder's own included (M26); a registration while a pin stands
// is refused; the flush's own install is skipped, and the file's pages dropped,
// when an event named the file after the flush froze its run; and an fsync whose
// leg flush the server refused returns the refusal.
// =============================================================================

static void m24_probe_on(void) {
    g_m24_log_n = 0;
    g_m24_path  = M23_PATH;
    g_m24_probe = true;
}

void test_dev9p_m24_change_pins_the_file(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    u32 hb = dev9p_wb_holders();
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Spoor *o = m23_peer(root, 2 /*ORDWR*/);
    wb_wire_reset();
    long w0 = dev9p.write(f, chunk, 256, 0);
    m24_probe_on();
    long wo = o ? dev9p.write(o, chunk + 512, 64, 512) : -1;
    u32 n1  = g_m24_log_n;
    u32 p1  = dev9p_wb_pins(fx_client(), M23_PATH);
    long wh = dev9p.write(f, chunk + 256, 64, 256);
    u32 n2  = g_m24_log_n;
    int sr  = o ? dev9p.wstat_native(o, T_WSTAT_MODE, 0600u, 0, 0, 0, NULL) : -1;
    u32 n3  = g_m24_log_n;
    u32 p3  = dev9p_wb_pins(fx_client(), M23_PATH);
    struct Spoor *t = m23_peer(root, 1 | 0x10 /*OWRITE|OTRUNC*/);
    u32 n4  = g_m24_log_n;
    u32 p4  = dev9p_wb_pins(fx_client(), M23_PATH);
    g_m24_probe = false;
    struct dev9p_priv *tp = t ? dev9p_priv_of(t) : NULL;
    bool t_elig = tp && tp->wb_eligible;
    u8  ty[8];
    u32 pn[8];
    for (u32 i = 0; i < 8; i++) { ty[i] = g_m24_type[i]; pn[i] = g_m24_pins[i]; }
    u32 holders1 = dev9p_wb_holders();
    int tcc = t ? d9_close(t) : -1;
    int occ = o ? d9_close(o) : -1;
    int fcc = d9_close(f);
    u32 holders2 = dev9p_wb_holders();
    m23_end(root);

    TEST_ASSERT(o != NULL, "a peer open for writing");
    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)wo, 64ull, "the peer's write is taken");
    TEST_EXPECT_EQ((u64)n1, 2ull, "two Twrites: the holder's run, then the peer's");
    TEST_ASSERT(ty[0] == P9_TWRITE && pn[0] == 1, "the pin stood over the leg's flush");
    TEST_ASSERT(ty[1] == P9_TWRITE && pn[1] == 1, "and over the peer's own Twrite");
    TEST_EXPECT_EQ((u64)p1, 0ull, "and was released once the write was done");
    TEST_EXPECT_EQ((u64)wh, 64ull, "the holder's next write is taken");
    TEST_EXPECT_EQ((u64)n2, 3ull, "and goes through: its anchor dropped");
    TEST_ASSERT(ty[2] == P9_TWRITE && pn[2] == 1, "the holder's own write-through pins too (M26)");
    TEST_EXPECT_EQ((u64)(s64)sr, 0ull, "the peer's mode change succeeds");
    TEST_EXPECT_EQ((u64)n3, 4ull, "with one Tsetattr");
    TEST_ASSERT(ty[3] == P9_TSETATTR && pn[3] == 1,
                "pinned though nothing was held: every change pins (M24a)");
    TEST_EXPECT_EQ((u64)p3, 0ull, "and released after it");
    TEST_ASSERT(t != NULL, "a truncating open");
    TEST_EXPECT_EQ((u64)n4, 5ull, "with one Tlopen");
    TEST_ASSERT(ty[4] == P9_TLOPEN && pn[4] == 1, "pinned over its Tlopen");
    TEST_EXPECT_EQ((u64)p4, 0ull, "and released by its refused registration");
    TEST_ASSERT(!t_elig, "which leaves it writing through: the file has a holder");
    TEST_EXPECT_EQ((u64)holders1, (u64)hb + 1ull, "one holder");
    TEST_EXPECT_EQ((u64)(s64)tcc, 0ull, "the truncating open closes");
    TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the peer closes");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder closes");
    TEST_EXPECT_EQ((u64)holders2, (u64)hb, "and leaves the registry");
}

// While a pin stands no open becomes the file's holder: a create-born open and
// a truncating one both write through for their lives. Once it goes, the next
// create-born open holds (the control).
void test_dev9p_m24_pin_refuses_a_holder(void) {
    u32 hb = dev9p_wb_holders();
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    fx_client()->loose = true;
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    dev9p_wb_test_pin(fx_client(), M23_PATH, true);
    u32 pins0 = dev9p_wb_pins(fx_client(), M23_PATH);
    struct Spoor *f1 = m23_create(root);
    struct dev9p_priv *p1 = f1 ? dev9p_priv_of(f1) : NULL;
    bool e1 = p1 && p1->wb_eligible;
    u32 holders1 = dev9p_wb_holders();
    m24_probe_on();
    struct Spoor *t = m23_peer(root, 1 | 0x10 /*OWRITE|OTRUNC*/);
    g_m24_probe = false;
    u32 tn    = g_m24_log_n;
    u8  tty   = g_m24_type[0];
    u32 tpins = g_m24_pins[0];
    struct dev9p_priv *tp = t ? dev9p_priv_of(t) : NULL;
    bool et = tp && tp->wb_eligible;
    u32 pins1    = dev9p_wb_pins(fx_client(), M23_PATH);
    u32 holders2 = dev9p_wb_holders();
    dev9p_wb_test_pin(fx_client(), M23_PATH, false);
    struct Spoor *f2 = m23_create(root);
    struct dev9p_priv *p2 = f2 ? dev9p_priv_of(f2) : NULL;
    bool e2 = p2 && p2->wb_eligible;
    u32 holders3 = dev9p_wb_holders();
    int c2 = f2 ? d9_close(f2) : -1;
    int ct = t ? d9_close(t) : -1;
    int c1 = f1 ? d9_close(f1) : -1;
    u32 holders4 = dev9p_wb_holders();
    m23_end(root);

    TEST_EXPECT_EQ((u64)pins0, 1ull, "the test's pin stands");
    TEST_ASSERT(f1 != NULL, "a create-born open");
    TEST_ASSERT(!e1, "does not hold while a pin stands");
    TEST_EXPECT_EQ((u64)holders1, (u64)hb, "nothing registered");
    TEST_ASSERT(t != NULL, "a truncating open");
    TEST_EXPECT_EQ((u64)tn, 1ull, "one Tlopen, with the test's pin standing");
    TEST_ASSERT(tty == P9_TLOPEN && tpins == 2,
                "a truncating open with no holder pins over its Tlopen too (M24a)");
    TEST_ASSERT(!et, "does not hold either");
    TEST_EXPECT_EQ((u64)pins1, 1ull, "and released its own pin: the test's alone stands");
    TEST_EXPECT_EQ((u64)holders2, (u64)hb, "nothing registered");
    TEST_ASSERT(f2 != NULL, "with the pin gone, a create-born open");
    TEST_ASSERT(e2, "holds (control)");
    TEST_EXPECT_EQ((u64)holders3, (u64)hb + 1ull, "one holder");
    TEST_EXPECT_EQ((u64)(s64)c2, 0ull, "the holder closes");
    TEST_EXPECT_EQ((u64)(s64)ct, 0ull, "the truncating open closes");
    TEST_EXPECT_EQ((u64)(s64)c1, 0ull, "the first create-born open closes");
    TEST_EXPECT_EQ((u64)holders4, (u64)hb, "and the registry is as it was");
}

// The flush's own install asks whether an event named the file after the run
// froze: one did (the responder raises it while the run is on the wire), so the
// install is skipped and the file's pages drop. The control, one variable away:
// an event naming another file installs as before.
void test_dev9p_m24_guard_skips_the_own_install(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct larder *l = &fx_client()->larder;
    u8  probe[16];
    u64 ps0 = 0;
    wb_wire_reset();
    long w0 = dev9p.write(f, chunk, 256, 0);
    u64 in0 = l->page_own_installs;
    u64 sk0 = l->page_own_skips;
    g_m24_event_path = 0x99u;
    int fe0  = dev9p.fsync(f, 0);
    u64 in1  = l->page_own_installs;
    u64 sk1  = l->page_own_skips;
    u32 pg1  = larder_page_serve(l, M23_PATH, 0, 0, sizeof(probe), 0, probe, &ps0);
    long w1  = dev9p.write(f, chunk + 256, 256, 256);
    g_m24_event_path = M23_PATH;
    int fe1  = dev9p.fsync(f, 0);
    u64 in2  = l->page_own_installs;
    u64 sk2  = l->page_own_skips;
    u32 pg2  = larder_page_serve(l, M23_PATH, 0, 0, sizeof(probe), 0, probe, &ps0);
    u32 seen = g_twrite_seen;
    u64 left = g_m24_event_path;
    g_m24_event_path = 0;
    int fcc  = d9_close(f);
    m23_end(root);

    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)(s64)fe0, 0ull, "its fsync lands the run");
    TEST_EXPECT_EQ(in1 - in0, 1ull, "and installs its page as own");
    TEST_EXPECT_EQ(sk1, sk0, "an event naming another file skips nothing (control)");
    TEST_EXPECT_EQ((u64)pg1, (u64)sizeof(probe), "the own page serves");
    TEST_EXPECT_EQ((u64)w1, 256ull, "the next write is held");
    TEST_EXPECT_EQ((u64)(s64)fe1, 0ull, "the next fsync lands it");
    TEST_EXPECT_EQ((u64)seen, 2ull, "one Twrite each");
    TEST_EXPECT_EQ(left, 0ull, "the event was raised while the run was on the wire");
    TEST_EXPECT_EQ(in2, in1, "an event naming the file since the freeze skips the install");
    TEST_EXPECT_EQ(sk2 - sk1, 1ull, "and is counted");
    TEST_EXPECT_EQ((u64)pg2, 0ull, "and the file's pages drop");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder closes, nothing lost");
}

// An fsync through another open writes back what the holder holds, and when the
// server refuses that run the fsync returns the refusal, as Linux reports a
// failed writeback to every descriptor's next fsync; the holder keeps its latch
// for its own report. A third open's fsync, which flushes nothing, is told of it
// by the record made at the refusal (vote M30a).
void test_dev9p_m25_peer_fsync_reports_a_refused_run(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Spoor *o  = m23_peer(root, 0 /*OREAD*/);
    struct Spoor *o2 = m23_peer(root, 0 /*OREAD*/);
    wb_wire_reset();
    long w0 = dev9p.write(f, chunk, 256, 0);
    g_twrite_fail_ecode = 28;   // ENOSPC
    int fo    = o ? dev9p.fsync(o, 0) : 1;
    u32 seen1 = g_twrite_seen;
    int fo2   = o2 ? dev9p.fsync(o2, 0) : 1;
    u32 seen2 = g_twrite_seen;
    long we   = dev9p.write(f, chunk + 256, 256, 256);
    int oc    = o ? d9_close(o) : -1;
    int oc2   = o2 ? d9_close(o2) : -1;
    int fcc   = d9_close(f);
    m23_end(root);

    TEST_ASSERT(o != NULL && o2 != NULL, "two peers");
    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)(s64)(-fo), 28ull, "the peer's fsync returns the refusal of the run it flushed");
    TEST_EXPECT_EQ((u64)seen1, 1ull, "one Twrite: the refused run");
    TEST_EXPECT_EQ((u64)(s64)(-fo2), 28ull, "a third open's fsync flushes nothing and is told of the refusal (M30a)");
    TEST_EXPECT_EQ((u64)seen2, 1ull, "and sends no Twrite");
    TEST_EXPECT_EQ((u64)(-we), 28ull, "the holder's next write reports the loss too");
    TEST_EXPECT_EQ((u64)(s64)oc, 0ull, "the peer closes");
    TEST_EXPECT_EQ((u64)(s64)oc2, 0ull, "the third open closes");
    TEST_EXPECT_EQ((u64)(s64)fcc, (u64)(s64)-28, "the holder's last close reports it");
}

static struct Proc *oc9_proc(struct Spoor *root, hidx_t *fd_out);

// Vote M26: the holder's own changes pin the file too -- its wstat over the flush
// of its own run and its Tsetattr, and its write-through after -- since its wire
// operation runs outside its wb_lock, and its entry can leave meanwhile.
void test_dev9p_m26_holder_changes_pin(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    wb_wire_reset();
    long w0 = dev9p.write(f, chunk, 256, 0);
    m24_probe_on();
    int  sr = dev9p.wstat_native(f, T_WSTAT_SIZE, 0, 0, 0, 128, NULL);
    u32  p1 = dev9p_wb_pins(fx_client(), M23_PATH);
    long wt = dev9p.write(f, chunk + 128, 64, 128);
    u32  p2 = dev9p_wb_pins(fx_client(), M23_PATH);
    g_m24_probe = false;
    u32 n = g_m24_log_n;
    u8  ty[3];
    u32 pn[3];
    for (u32 i = 0; i < 3; i++) { ty[i] = g_m24_type[i]; pn[i] = g_m24_pins[i]; }
    int fcc = d9_close(f);
    m23_end(root);

    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)(s64)sr, 0ull, "its truncate succeeds");
    TEST_EXPECT_EQ((u64)n, 3ull, "a Twrite, a Tsetattr and a Twrite");
    TEST_ASSERT(ty[0] == P9_TWRITE && pn[0] == 1, "the holder's wstat lands its own run under its pin");
    TEST_ASSERT(ty[1] == P9_TSETATTR && pn[1] == 1, "and pins over its own Tsetattr (M26)");
    TEST_EXPECT_EQ((u64)p1, 0ull, "released once its drops are done");
    TEST_EXPECT_EQ((u64)wt, 64ull, "its next write is taken");
    TEST_ASSERT(ty[2] == P9_TWRITE && pn[2] == 1, "and goes through under its pin (M26)");
    TEST_EXPECT_EQ((u64)p2, 0ull, "released after it");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder closes");
}

// Vote M27: a run a closer lost is recorded against the file on its client. An
// open made before the loss, or after it while nobody had been told, hears it at
// its next fsync, once, as EIO (the space errnos as they are, vote M28); an open
// made after one was told hears nothing. A full table evicts its oldest record,
// and that loss is told to nobody: one record fewer, and it is told (the control).
void test_dev9p_m27_lost_run_reaches_the_next_fsync(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    // A session that stages names its opens (vote M33), and told-once is a named
    // open's: an unnamed report marks nothing (m35_unnamed_report_marks_no_record_told).
    fx_client()->loose = true;
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    dev9p_wb_test_loss(fx_client(), 0x2000u, -T_E_IO);        // the oldest record
    struct Spoor *a = m23_peer(root, 0 /*OREAD*/);           // before the loss
    dev9p_wb_test_loss(fx_client(), M23_PATH, -T_E_INTR);
    struct Spoor *b = m23_peer(root, 0 /*OREAD*/);           // after it, nobody told
    int fa1 = a ? dev9p.fsync(a, 0) : 1;
    int fa2 = a ? dev9p.fsync(a, 0) : 1;
    int fb1 = b ? dev9p.fsync(b, 0) : 1;
    struct Spoor *c = m23_peer(root, 0 /*OREAD*/);           // after one was told
    int fc1 = c ? dev9p.fsync(c, 0) : 1;
    dev9p_wb_test_loss(fx_client(), M23_PATH, -T_E_NOSPC);
    int fc2 = c ? dev9p.fsync(c, 0) : 1;
    int fb2 = b ? dev9p.fsync(b, 0) : 1;
    struct Spoor *d = m23_peer(root, 0 /*OREAD*/);
    struct Spoor *e = m23_peer(root, 0 /*OREAD*/);
    dev9p_wb_test_loss(fx_client(), M23_PATH, -T_E_IO);
    for (u32 i = 0; i + 1u < P9_WB_LOSS_MAX; i++)
        dev9p_wb_test_loss(fx_client(), 0x1000u + i, -T_E_IO);
    int fe1 = e ? dev9p.fsync(e, 0) : 1;
    dev9p_wb_test_loss(fx_client(), 0x1000u + P9_WB_LOSS_MAX, -T_E_IO);
    int fd1 = d ? dev9p.fsync(d, 0) : 1;
    int ca = a ? d9_close(a) : -1, cb = b ? d9_close(b) : -1, cc = c ? d9_close(c) : -1;
    int cd = d ? d9_close(d) : -1, ce = e ? d9_close(e) : -1;
    m23_end(root);

    TEST_ASSERT(a && b && c && d && e, "five opens of the file");
    TEST_EXPECT_EQ((u64)(s64)fa1, (u64)(s64)-T_E_IO, "an open made before the loss hears it at its next fsync, as EIO");
    TEST_EXPECT_EQ((u64)(s64)fa2, 0ull, "once");
    TEST_EXPECT_EQ((u64)(s64)fb1, (u64)(s64)-T_E_IO, "an open made after it while nobody had been told hears it too");
    TEST_EXPECT_EQ((u64)(s64)fc1, 0ull, "an open made after one was told hears nothing");
    TEST_EXPECT_EQ((u64)(s64)fc2, (u64)(s64)-T_E_NOSPC, "a later loss reaches it, ENOSPC as it is");
    TEST_EXPECT_EQ((u64)(s64)fb2, (u64)(s64)-T_E_NOSPC, "and every open behind it");
    TEST_EXPECT_EQ((u64)(s64)fe1, (u64)(s64)-T_E_IO, "with one slot to spare the record survives (control)");
    TEST_EXPECT_EQ((u64)(s64)fd1, 0ull, "evicted as the oldest, its loss is told to nobody");
    TEST_ASSERT(ca == 0 && cb == 0 && cc == 0 && cd == 0 && ce == 0, "every open closes");
}

// A holder whose last reference goes with a run staged hands the run to a closer
// with its clunk. A test's bare client has none, so the run is lost, and recorded
// (vote M27): a peer opened before hears it at its next fsync, once.
void test_dev9p_m27_unhanded_run_is_recorded(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    wb_wire_reset();
    long w0 = dev9p.write(f, chunk, 256, 0);
    p9_close_flush_quiet_for_test(true);
    spoor_clunk(f);                  // its last reference, with no descriptor's close
    p9_close_flush_quiet_for_test(false);
    u32 seen = g_twrite_seen;
    int f1  = o ? dev9p.fsync(o, 0) : 1;
    int f2  = o ? dev9p.fsync(o, 0) : 1;
    int occ = o ? d9_close(o) : -1;
    m23_end(root);

    TEST_ASSERT(o != NULL, "a peer");
    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)seen, 0ull, "the run never reached the server");
    TEST_EXPECT_EQ((u64)(s64)f1, (u64)(s64)-T_E_IO, "the peer's next fsync hears the loss");
    TEST_EXPECT_EQ((u64)(s64)f2, 0ull, "once");
    TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the peer closes");
}

// Votes M30, M30a: a refused run is recorded at its refusal, so a last close
// whose flush the server refuses tells the file's other opens at their next
// fsync, once, whether or not its own answer reaches a program (an exit's close
// reaches none). The control, one variable away: the server takes the run, and
// the peer hears nothing.
void test_dev9p_m30_closing_refusal_reaches_a_peer(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 3; i++) {
        bool refuse = i != 0, heard = i == 1;
        struct Spoor *root = NULL;
        struct Spoor *f = wb_make_created(&root);
        TEST_ASSERT(f != NULL, "create");
        struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
        wb_wire_reset();
        long w0 = dev9p.write(f, chunk, 256, 0);
        g_twrite_fail_ecode = refuse ? 28u : 0u;   // ENOSPC
        p9_close_flush_quiet_for_test(true);
        int frc = dev9p.fd_close(f, heard);
        p9_close_flush_quiet_for_test(false);
        int crc  = spoor_clunk_rc(f);
        u32 seen = g_twrite_seen;
        int f1   = o ? dev9p.fsync(o, 0) : 1;
        int f2   = o ? dev9p.fsync(o, 0) : 1;
        int occ  = o ? d9_close(o) : -1;
        m23_end(root);

        TEST_ASSERT(o != NULL, "a peer opened before the close");
        TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
        TEST_EXPECT_EQ((u64)seen, 1ull, "its last close sends the run");
        TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "and the slot's reference goes");
        if (!refuse) {
            TEST_EXPECT_EQ((u64)(s64)frc, 0ull, "the server takes the run (control)");
            TEST_EXPECT_EQ((u64)(s64)f1, 0ull, "and the peer hears nothing");
        } else {
            TEST_EXPECT_EQ((u64)(s64)(-frc), 28ull,
                           heard ? "the heard close reports the refusal to its program"
                                 : "the unheard close reports it to nobody");
            TEST_EXPECT_EQ((u64)(s64)(-f1), 28ull,
                           heard ? "the peer's next fsync hears it too, ENOSPC as it is"
                                 : "the peer's next fsync hears it, ENOSPC as it is");
            TEST_EXPECT_EQ((u64)(s64)f2, 0ull, "once");
        }
        TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the peer closes");
    }
}

// Vote M30a: a refused run is recorded once, at its refusal, under the holder's
// lock. A peer whose fsync's leg met the refusal returns it and is caught up, so
// it is not told again -- not by its next fsync, nor after the holder's unheard
// last close reports the latch again. A third open made before is told by the
// record, once; an open made after one was told hears nothing.
void test_dev9p_m30a_a_loss_is_told_once(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    struct Spoor *q = m23_peer(root, 0 /*OREAD*/);
    wb_wire_reset();
    long w0 = dev9p.write(f, chunk, 256, 0);
    g_twrite_fail_ecode = T_E_ACCES;   // crosses the client as itself: EIO is M28's
    int fo1 = o ? dev9p.fsync(o, 0) : 1;      // its leg meets the refusal
    int fo2 = o ? dev9p.fsync(o, 0) : 1;
    int fq1 = q ? dev9p.fsync(q, 0) : 1;
    int fq2 = q ? dev9p.fsync(q, 0) : 1;
    p9_close_flush_quiet_for_test(true);
    int frc = dev9p.fd_close(f, false);       // an exit's close: the latch again
    p9_close_flush_quiet_for_test(false);
    int crc = spoor_clunk_rc(f);
    int fo3 = o ? dev9p.fsync(o, 0) : 1;
    int fq3 = q ? dev9p.fsync(q, 0) : 1;
    struct Spoor *r = m23_peer(root, 0 /*OREAD*/);
    int fr1  = r ? dev9p.fsync(r, 0) : 1;
    u32 seen = g_twrite_seen;
    int oc = o ? d9_close(o) : -1, qc = q ? d9_close(q) : -1, rcl = r ? d9_close(r) : -1;
    m23_end(root);

    TEST_ASSERT(o && q && r, "three peers");
    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)(s64)fo1, (u64)(s64)-T_E_IO, "the peer whose leg met the refusal returns it, as EIO");
    TEST_EXPECT_EQ((u64)(s64)fo2, 0ull, "and is not told it again");
    TEST_EXPECT_EQ((u64)(s64)fq1, (u64)(s64)-T_E_IO, "a third open made before is told by the record");
    TEST_EXPECT_EQ((u64)(s64)fq2, 0ull, "once");
    TEST_EXPECT_EQ((u64)(s64)frc, (u64)(s64)-T_E_IO, "the holder's unheard last close reports its latch");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "and its slot's reference goes");
    TEST_EXPECT_EQ((u64)(s64)fo3, 0ull, "which tells the peer nothing new");
    TEST_EXPECT_EQ((u64)(s64)fq3, 0ull, "nor the third open");
    TEST_EXPECT_EQ((u64)(s64)fr1, 0ull, "an open made after one was told hears nothing");
    TEST_EXPECT_EQ((u64)seen, 1ull, "one Twrite: the refused run");
    TEST_ASSERT(oc == 0 && qc == 0 && rcl == 0, "every peer closes");
}

// Vote M30a: every fsync that reports a loss brings its open up to date, the
// holder's own included, so its refused fsync marks the record told: an open made
// after it hears nothing, as on Linux. The control, one variable away (when the
// open was made): an open made before is told by the record, once.
void test_dev9p_m30a_holders_fsync_marks_the_loss_told(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    wb_wire_reset();
    long w0 = dev9p.write(f, chunk, 256, 0);
    g_twrite_fail_ecode = T_E_ACCES;   // crosses the client as itself: EIO is M28's
    int fh1 = dev9p.fsync(f, 0);
    g_twrite_fail_ecode = 0;
    struct Spoor *a = m23_peer(root, 0 /*OREAD*/);
    int fa1 = a ? dev9p.fsync(a, 0) : 1;
    int fo1 = o ? dev9p.fsync(o, 0) : 1;
    int fo2 = o ? dev9p.fsync(o, 0) : 1;
    int fh2 = dev9p.fsync(f, 0);
    u32 seen = g_twrite_seen;
    int oc = o ? d9_close(o) : -1, ac = a ? d9_close(a) : -1;
    int hc = d9_close(f);
    m23_end(root);

    TEST_ASSERT(o && a, "a peer opened before the holder's fsync and one after");
    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)(s64)fh1, (u64)(s64)-T_E_IO, "the holder's fsync is refused, as EIO");
    TEST_EXPECT_EQ((u64)(s64)fa1, 0ull, "an open made after the holder was told hears nothing");
    TEST_EXPECT_EQ((u64)(s64)fo1, (u64)(s64)-T_E_IO, "CONTROL: an open made before is told by the record");
    TEST_EXPECT_EQ((u64)(s64)fo2, 0ull, "CONTROL: once");
    TEST_EXPECT_EQ((u64)(s64)fh2, (u64)(s64)-T_E_IO, "the holder's latch answers again");
    TEST_EXPECT_EQ((u64)seen, 1ull, "one Twrite: the refused run");
    TEST_EXPECT_EQ((u64)(s64)hc, (u64)(s64)-T_E_IO, "the holder's last close reports its latch");
    TEST_ASSERT(oc == 0 && ac == 0, "both peers close");
}

// Vote M31's fixtures: a loose cacheable session; a create of wbfile whose new
// file the server names by generation `gen`, or by none; an open of wbfile through
// a walk that asks the generation, which the server answers `gen`.
static void lk_drop(struct Spoor *c);

static struct Spoor *m31_root_on(bool fifo) {
    struct Spoor *root = open_client_and_root(fifo);
    if (!root) return NULL;
    fx_client()->loose = true;
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    return root;
}

static struct Spoor *m31_root(void) {
    return m31_root_on(false);
}

static struct Spoor *m31_create(struct Spoor *root, bool named, u64 gen) {
    g_ga_valid = named ? (P9_GETATTR_BASIC | P9_GETATTR_GEN) : P9_GETATTR_BASIC;
    g_ga_gen   = gen;
    struct Spoor *f = m23_create(root);
    g_ga_valid = 0x7ffu;
    return f;
}

static struct Spoor *m31_peer(struct Spoor *root, u64 gen) {
    struct Spoor *nc = spoor_clone(root);
    if (!nc) return NULL;
    const char *names[1] = { "wbfile" };
    size_t lens[1] = { 6 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    g_wga_path_base  = M23_PATH;
    g_tlopen_path_ov = M23_PATH;
    g_ga_gen         = gen;
    struct Walkqid *w = dev9p.walk_attrs(root, nc, names, lens, 1, sts);
    if (w == DEV_WALK_ATTRS_UNSUPPORTED) w = NULL;
    bool bound = w && w->nqid == 1 && w->spoor == nc;
    if (w) walkqid_free(w);
    if (!bound) {
        nc->aux = NULL;                 // unbound, the clone shares root's priv
        spoor_unref(nc);
        return NULL;
    }
    struct Spoor *o = dev9p.open(nc, 0 /*OREAD*/);
    if (!o) spoor_clunk(nc);
    return o;
}

// Vote M31: a deleted file's unheard loss is its own. A new file at its inode
// number, which the server names by another generation, is not told it. The
// controls, one variable away: the same generation is the same file, and a server
// that names none leaves the number alone to name it, so each is told, once.
void test_dev9p_m31_a_dead_files_loss_is_not_the_new_files(void) {
    for (u32 i = 0; i < 3; i++) {
        bool other = i == 1, named = i != 2;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        dev9p_wb_test_loss_gen(fx_client(), M23_PATH, 0x51u, -T_E_IO);   // the dead file's
        struct Spoor *f = m31_create(root, named, other ? 0x52u : 0x51u);
        struct dev9p_priv *fp = f ? dev9p_priv_of(f) : NULL;
        bool e = fp && fp->wb_eligible;
        int f1 = f ? dev9p.fsync(f, 0) : 1;
        int f2 = f ? dev9p.fsync(f, 0) : 1;
        int fc = f ? d9_close(f) : -1;
        m23_end(root);

        TEST_ASSERT(f != NULL, "a create at the dead file's number");
        TEST_ASSERT(e, "it holds");
        if (other) {
            TEST_EXPECT_EQ((u64)(s64)f1, 0ull,
                           "another generation: the dead file's loss is not the new file's");
        } else {
            TEST_EXPECT_EQ((u64)(s64)f1, (u64)(s64)-T_E_IO,
                           named ? "CONTROL: the same generation is told"
                                 : "CONTROL: a server that names no generation: told by number");
            TEST_EXPECT_EQ((u64)(s64)f2, 0ull, "CONTROL: once");
        }
        TEST_EXPECT_EQ((u64)(s64)fc, 0ull, "it closes");
    }
}

// Vote M31: Stratum gives a deleted file's inode number to the next file created,
// while the dead file's holder keeps its entry until its last close. A new file at
// that number, of another generation, holds; its fsync neither lands the dead
// holder's run nor hears that run refused; the dead holder's last close tells its
// own file's other open, once. The control, one variable away (the server names
// the same generation): the second create is the same file, which has a holder, so
// it writes through, and its fsync lands the holder's run and hears it refused.
void test_dev9p_m31_a_new_file_at_a_dead_files_number(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 2; i++) {
        bool reborn = i == 1;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        struct Spoor *f1 = m31_create(root, true, 0x51u);
        struct Spoor *o  = f1 ? m31_peer(root, 0x51u) : NULL;
        wb_wire_reset();
        long w0 = f1 ? dev9p.write(f1, chunk, 256, 0) : -1;
        g_twrite_fail_ecode = T_E_STALE;         // the next Twrite: the dead file's fid
        struct Spoor *f2 = f1 ? m31_create(root, true, reborn ? 0x52u : 0x51u) : NULL;
        struct dev9p_priv *p2 = f2 ? dev9p_priv_of(f2) : NULL;
        bool e2   = p2 && p2->wb_eligible;
        int  s1   = f2 ? dev9p.fsync(f2, 0) : 1;
        u32  seen1 = g_twrite_seen;
        int  c1   = f1 ? d9_close(f1) : 1;
        u32  seen2 = g_twrite_seen;
        g_twrite_fail_ecode = 0;
        int  fo1 = o ? dev9p.fsync(o, 0) : 1;
        int  fo2 = o ? dev9p.fsync(o, 0) : 1;
        int  s2  = f2 ? dev9p.fsync(f2, 0) : 1;
        int  oc  = o ? d9_close(o) : -1, c2 = f2 ? d9_close(f2) : -1;
        m23_end(root);

        TEST_ASSERT(f1 && o && f2, "a holder, its file's other open, and a second create");
        TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
        if (reborn) {
            TEST_ASSERT(e2, "a new file at the dead file's number holds");
            TEST_EXPECT_EQ((u64)(s64)s1, 0ull, "its fsync succeeds");
            TEST_EXPECT_EQ((u64)seen1, 0ull, "and lands nothing of the dead holder's");
            TEST_EXPECT_EQ((u64)(s64)c1, (u64)(s64)-T_E_IO,
                           "the dead holder's last close meets the refusal, as EIO");
            TEST_EXPECT_EQ((u64)seen2, 1ull, "sending its run");
            TEST_EXPECT_EQ((u64)(s64)s2, 0ull, "the new file's open is not told it");
        } else {
            TEST_ASSERT(!e2, "CONTROL: the same file has a holder: the second create writes through");
            TEST_EXPECT_EQ((u64)(s64)s1, (u64)(s64)-T_E_IO,
                           "CONTROL: its fsync lands the holder's run and hears it refused");
            TEST_EXPECT_EQ((u64)seen1, 1ull, "CONTROL: one Twrite");
            TEST_EXPECT_EQ((u64)(s64)c1, (u64)(s64)-T_E_IO,
                           "CONTROL: the holder's last close reports its latch");
            TEST_EXPECT_EQ((u64)seen2, 1ull, "CONTROL: and sends nothing more");
            TEST_EXPECT_EQ((u64)(s64)s2, 0ull, "CONTROL: told once");
        }
        TEST_EXPECT_EQ((u64)(s64)fo1, (u64)(s64)-T_E_IO, "the dead file's other open is told of the loss");
        TEST_EXPECT_EQ((u64)(s64)fo2, 0ull, "once");
        TEST_ASSERT(oc == 0 && c2 == 0, "both close");
    }
}

// Vote M31: every leg of a file at a dead holder's number skips the dead holder's
// run: the walk that names the file and the open after it, a stat by name the
// Larder serves (named by the generation the Larder keeps), and a cached open (the
// same). The dead holder's run goes at its own last close. The control, one
// variable away (the server names the holder's generation): the walk's leg lands
// the holder's run.
void test_dev9p_m31_legs_skip_a_dead_holder(void) {
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 9 + 1);
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    const char *names[1] = { "wbfile" };
    size_t lens[1] = { 6 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    for (u32 i = 0; i < 2; i++) {
        bool reborn = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        struct Spoor *f1 = m31_create(root, true, 0x51u);
        wb_wire_reset();
        long w0 = f1 ? dev9p.write(f1, chunk, 256, 0) : -1;
        struct Spoor *n = f1 ? m31_peer(root, reborn ? 0x52u : 0x51u) : NULL;
        u32 seen_n = g_twrite_seen;
        // The control's holder stages again, for the stat by name to land.
        long w1 = (!reborn && n) ? dev9p.write(f1, chunk + 256, 256, 256) : 0;
        u32 seen_w1 = g_twrite_seen;
        u32 wga0 = g_wga_seen;
        struct Walkqid *q = n ? dev9p.walk_attrs(root, NULL, names, lens, 1, sts) : NULL;
        if (q == DEV_WALK_ATTRS_UNSUPPORTED) q = NULL;
        bool served = q && q->nqid == 1 && q->spoor == NULL && g_wga_seen == wga0;
        if (q) walkqid_free(q);
        u32 seen_q = g_twrite_seen;
        // And again, for the cached open's leg.
        long w2 = (!reborn && n) ? dev9p.write(f1, chunk + 512, 256, 512) : 0;
        u32 seen_w2 = g_twrite_seen;
        struct Spoor *co = NULL;
        if (n) {
            struct larder *l = &fx_client()->larder;
            larder_page_install(l, larder_gen_snapshot(l), M23_PATH, 0, 0, data, (u32)sizeof(data));
            co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
        }
        struct dev9p_priv *cp = co ? dev9p_priv_of(co) : NULL;
        bool cached = cp && cp->cached_open;
        u32 seen_co = g_twrite_seen;
        if (co) { spoor_clunk(co); (void)p9_client_reader_pump_ready(fx_client()); }
        int ncl = n ? d9_close(n) : -1;
        int c1 = f1 ? d9_close(f1) : -1;
        u32 seen_end = g_twrite_seen;
        m23_end(root);

        TEST_ASSERT(f1 && n, "a holder and an open through a walk that asks the generation");
        TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
        if (reborn) {
            TEST_EXPECT_EQ((u64)seen_n, 0ull,
                           "the walk naming another generation, and its open, land nothing of the dead holder's");
            TEST_ASSERT(served, "the Larder serves a stat by name of the file");
            TEST_EXPECT_EQ((u64)seen_q, 0ull, "and its leg, named by the Larder's generation, lands nothing");
            TEST_ASSERT(cached, "a cached open of the file is minted");
            TEST_EXPECT_EQ((u64)seen_co, 0ull, "and its leg lands nothing");
            TEST_EXPECT_EQ((u64)seen_end, 1ull, "the dead holder's run goes at its own last close");
        } else {
            TEST_EXPECT_EQ((u64)seen_n, 1ull, "CONTROL: the holder's generation: the walk's leg lands its run");
            TEST_EXPECT_EQ((u64)w1, 256ull, "CONTROL: the holder stages a second run");
            TEST_EXPECT_EQ((u64)seen_w1, 1ull, "CONTROL: held");
            TEST_EXPECT_EQ((u64)seen_q, 2ull,
                           "CONTROL: a stat by name, its leg named by the Larder's generation, the holder's, lands the run");
            TEST_ASSERT(!served, "CONTROL: and then asks the server, the attr the flush dropped (12.6)");
            TEST_EXPECT_EQ((u64)w2, 256ull, "CONTROL: the holder stages a third run");
            TEST_EXPECT_EQ((u64)seen_w2, 2ull, "CONTROL: held");
            TEST_ASSERT(!cached, "CONTROL: a cached open of the held file falls back");
            TEST_EXPECT_EQ((u64)seen_co, 3ull, "CONTROL: after its leg lands the run");
            TEST_EXPECT_EQ((u64)seen_end, 3ull, "CONTROL: and nothing is left for the close");
        }
        TEST_ASSERT(ncl == 0 && c1 == 0, "both close");
    }
}

// Vote M31: a create asks its new file's generation with one Tgetattr, on a loose
// cacheable session only, and one that cannot learn it writes through: its name
// could not tell its file from a dead one's. The control, one variable away (the
// Tgetattr is answered): the create holds, named by the generation, and stages.
void test_dev9p_m31_create_that_cannot_learn_writes_through(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 3; i++) {
        bool answered = i == 0, strict = i == 2;
        struct Spoor *root = strict ? make_open_client_and_root() : m31_root();
        TEST_ASSERT(root != NULL, "root");
        u32 ga0 = g_tgetattr_seen;
        g_tgetattr_mask = 0;
        g_ga_fail_ecode = (answered || strict) ? 0u : (u32)T_E_IO;
        struct Spoor *f = m31_create(root, true, 0x61u);
        g_ga_fail_ecode = 0;
        u32 asked = g_tgetattr_seen - ga0;
        u64 mask  = g_tgetattr_mask;
        struct dev9p_priv *fp = f ? dev9p_priv_of(f) : NULL;
        bool e   = fp && fp->wb_eligible;
        u8 ident = fp ? __atomic_load_n(&fp->lock_ident, __ATOMIC_ACQUIRE) : 0xff;
        u64 gen  = fp ? __atomic_load_n(&fp->lock_gen, __ATOMIC_RELAXED) : 0;
        wb_wire_reset();
        long w0  = f ? dev9p.write(f, chunk, 256, 0) : -1;
        u32 seen = g_twrite_seen;
        int fc   = f ? d9_close(f) : -1;
        m23_end(root);

        TEST_ASSERT(f != NULL, "a create");
        TEST_EXPECT_EQ((u64)w0, 256ull, "its write is taken");
        if (strict) {
            TEST_EXPECT_EQ((u64)asked, 0ull, "a strict session's create asks nothing");
            TEST_ASSERT(!e, "and writes through");
            TEST_EXPECT_EQ((u64)seen, 1ull, "its write on the wire");
        } else {
            TEST_EXPECT_EQ((u64)asked, 1ull, "a loose cacheable create asks once");
            TEST_ASSERT((mask & P9_GETATTR_GEN) != 0, "for the generation");
            if (answered) {
                TEST_ASSERT(e, "CONTROL: answered, it holds");
                TEST_EXPECT_EQ((u64)ident, (u64)DEV9P_IDENT_GEN, "CONTROL: named by the generation");
                TEST_EXPECT_EQ(gen, 0x61ull, "CONTROL: the new file's");
                TEST_EXPECT_EQ((u64)seen, 0ull, "CONTROL: and stages");
            } else {
                TEST_ASSERT(!e, "a create that cannot learn its generation does not hold");
                TEST_EXPECT_EQ((u64)ident, (u64)DEV9P_IDENT_UNKNOWN, "and knows no identity");
                TEST_EXPECT_EQ((u64)seen, 1ull, "its write goes through");
            }
        }
        TEST_EXPECT_EQ((u64)(s64)fc, 0ull, "it closes");
    }
}

// Votes M27, M31: a create samples the file's lost runs, so a loss told before it
// is not told to it. The control, one variable away (nobody told the loss): its
// first fsync is told, once.
void test_dev9p_m27_create_samples_the_record(void) {
    for (u32 i = 0; i < 2; i++) {
        bool told = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        dev9p_wb_test_loss(fx_client(), M23_PATH, -T_E_IO);
        struct Spoor *a = told ? m23_peer(root, 0 /*OREAD*/) : NULL;
        int fa = a ? dev9p.fsync(a, 0) : 1;
        struct Spoor *f = m23_create(root);
        int f1 = f ? dev9p.fsync(f, 0) : 1;
        int f2 = f ? dev9p.fsync(f, 0) : 1;
        int ac = a ? d9_close(a) : 0, fc = f ? d9_close(f) : -1;
        m23_end(root);

        TEST_ASSERT(f != NULL, "a create of the file");
        if (told) {
            TEST_ASSERT(a != NULL, "a peer");
            TEST_EXPECT_EQ((u64)(s64)fa, (u64)(s64)-T_E_IO, "premise: the peer's fsync tells the loss");
            TEST_EXPECT_EQ((u64)(s64)f1, 0ull, "a create after the loss was told hears nothing");
        } else {
            TEST_EXPECT_EQ((u64)(s64)f1, (u64)(s64)-T_E_IO, "CONTROL: nobody told it: the create's fsync is told");
            TEST_EXPECT_EQ((u64)(s64)f2, 0ull, "CONTROL: once");
        }
        TEST_ASSERT(ac == 0 && fc == 0, "both close");
    }
}

// Votes M22a, M27: a navigation handle, which fsync accepts, samples the file's
// lost runs at its walk, either walk: a loss told before the walk is not told to
// it. The control, one variable away (nobody told the loss): its first fsync is
// told, once.
static struct Spoor *m27_nav(struct Spoor *root, bool attrs) {
    struct Spoor *nc = spoor_clone(root);
    if (!nc) return NULL;
    const char *names[1] = { "wbfile" };
    size_t lens[1] = { 6 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    g_twalk_path_ov = M23_PATH;
    g_wga_path_base = M23_PATH;
    struct Walkqid *w = attrs ? dev9p.walk_attrs(root, nc, names, lens, 1, sts)
                              : dev9p.walk(root, nc, names, 1);
    if (w == DEV_WALK_ATTRS_UNSUPPORTED) w = NULL;
    bool bound = w && w->nqid == 1 && dev9p_priv_of(nc) != dev9p_priv_of(root);
    if (w) walkqid_free(w);
    if (!bound) {
        nc->aux = NULL;
        spoor_unref(nc);
        return NULL;
    }
    return nc;
}

void test_dev9p_m27_navigation_handle_samples_at_its_walk(void) {
    for (u32 i = 0; i < 4; i++) {
        bool attrs = i >= 2, told = (i & 1u) == 0;
        struct Spoor *root = make_open_client_and_root();
        TEST_ASSERT(root != NULL, "root");
        fx_client()->loose = true;     // the peer is named, so its report marks the record told
        __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
        dev9p_wb_test_loss(fx_client(), M23_PATH, -T_E_IO);
        struct Spoor *a = told ? m23_peer(root, 0 /*OREAD*/) : NULL;
        int fa = a ? dev9p.fsync(a, 0) : 1;
        struct Spoor *nav = m27_nav(root, attrs);
        bool plain = nav && nav->qid.path == M23_PATH && nav->qid.type == 0;
        int fn1 = nav ? dev9p.fsync(nav, 0) : 1;
        int fn2 = nav ? dev9p.fsync(nav, 0) : 1;
        int ac = a ? d9_close(a) : 0;
        if (nav) lk_drop(nav);
        m23_end(root);

        TEST_ASSERT(plain, attrs ? "a navigation handle on the file, through the walk that asks attributes"
                                 : "a navigation handle on the file, through the plain walk");
        if (told) {
            TEST_ASSERT(a != NULL, "a peer");
            TEST_EXPECT_EQ((u64)(s64)fa, (u64)(s64)-T_E_IO, "premise: the peer's fsync tells the loss");
            TEST_EXPECT_EQ((u64)(s64)fn1, 0ull,
                           "a navigation handle walked after the loss was told hears nothing");
        } else {
            TEST_EXPECT_EQ((u64)(s64)fn1, (u64)(s64)-T_E_IO,
                           "CONTROL: nobody told it: the handle's first fsync is told");
            TEST_EXPECT_EQ((u64)(s64)fn2, 0ull, "CONTROL: once");
        }
        TEST_EXPECT_EQ((u64)(s64)ac, 0ull, "the peer closes");
    }
}

// Round 7 F5 (LARDER-DESIGN 12.6): an fsync told of a loss still writes back its
// own open's run first, as Linux's writes back before it reports, and skips only
// the Tfsync. The control, one variable away (no loss recorded): the same fsync
// writes the run back and syncs.
void test_dev9p_m27_told_fsync_writes_back_first(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 2; i++) {
        bool lost = i == 0;
        struct Spoor *root = NULL;
        struct Spoor *f = wb_make_created(&root);
        TEST_ASSERT(f != NULL, "create");
        if (lost) dev9p_wb_test_loss(fx_client(), M23_PATH, -T_E_IO);   // older than the run
        wb_wire_reset();
        g_tfsync_seen = 0;
        long w0  = dev9p.write(f, chunk, 256, 0);
        int  f1  = dev9p.fsync(f, 0);
        u32  seen = g_twrite_seen, len = g_twrite_cap_len, fs1 = g_tfsync_seen;
        int  f2  = dev9p.fsync(f, 0);
        u32  fs2 = g_tfsync_seen;
        int  fc  = d9_close(f);
        m23_end(root);

        TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
        TEST_EXPECT_EQ((u64)seen, 1ull, "its fsync writes its run back");
        TEST_EXPECT_EQ((u64)len, 256ull, "all of it");
        if (lost) {
            TEST_EXPECT_EQ((u64)(s64)f1, (u64)(s64)-T_E_IO, "and is told the older loss");
            TEST_EXPECT_EQ((u64)fs1, 0ull, "skipping only the Tfsync");
            TEST_EXPECT_EQ((u64)(s64)f2, 0ull, "once");
            TEST_EXPECT_EQ((u64)fs2, 1ull, "the next fsync syncs");
        } else {
            TEST_EXPECT_EQ((u64)(s64)f1, 0ull, "CONTROL: with no loss it succeeds");
            TEST_EXPECT_EQ((u64)fs1, 1ull, "CONTROL: and syncs");
        }
        TEST_EXPECT_EQ((u64)(s64)fc, 0ull, "the holder closes");
    }
}

// One ring FSYNC of registered handle `h`, waited for: its CQE's result, or 1 when
// no CQE of its own came.
static s64 d9_ring_fsync(struct Loom *l, u32 h) {
    struct loom_ring_hdr *hdr = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_sqe *sqes = (struct loom_sqe *)(l->ring_kva + l->sqe_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);
    u32 *sqa  = (u32 *)(l->ring_kva + l->sq_array_off);
    u32 t     = hdr->sq_tail;
    u32 slot  = t & (l->sq_entries - 1u);
    struct loom_sqe *s = &sqes[slot];
    for (u32 i = 0; i < sizeof(*s); i++) ((u8 *)s)[i] = 0;
    s->opcode     = LOOM_OP_FSYNC;
    s->handle_idx = h;
    s->user_data  = 0xF5000000u + t;
    sqa[slot] = slot;
    u32 c0 = l->cq_tail;
    __atomic_store_n(&hdr->sq_tail, t + 1u, __ATOMIC_RELEASE);
    if (loom_enter(l, 1, 1, 0) != 1 || l->cq_tail != c0 + 1u) return 1;
    struct loom_cqe *q = &cqes[c0 & (l->cq_entries - 1u)];
    __atomic_store_n(&hdr->cq_head, c0 + 1u, __ATOMIC_RELEASE);   // reaped
    return q->user_data == 0xF5000000u + t ? (s64)q->result : 1;
}

// Vote M32: a ring FSYNC whose Tfsync succeeds is told the file's lost runs as an
// fsync is, once, ENOSPC as it is, and its open is caught up. Each control is one
// variable away: before the loss the same FSYNC hears nothing; a FSYNC whose
// Tfsync fails returns that failure and tells nothing, so the next one is told.
// The ring lands nothing first: every FSYNC reaches the server.
void test_dev9p_m32_ring_fsync_is_told(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    struct Loom *l = o ? loom_create(8, 16, false) : NULL;
    int reg = -1;
    if (l) {
        rights_t rt = RIGHT_READ;
        spoor_ref(o);                             // the table adopts this one
        reg = loom_register_handles(l, &o, &rt, 1);
        if (reg != 0) spoor_clunk(o);
    }
    s64 r0 = 1, r1 = 1, r2 = 1, r3 = 1, r4 = 1, r5 = 1;
    int fo = 1;
    u32 fs = 0;
    if (reg == 0) {
        g_tfsync_seen = 0;
        r0 = d9_ring_fsync(l, 0);
        dev9p_wb_test_loss(fx_client(), M23_PATH, -T_E_NOSPC);
        r1 = d9_ring_fsync(l, 0);
        r2 = d9_ring_fsync(l, 0);
        fo = dev9p.fsync(o, 0);
        dev9p_wb_test_loss(fx_client(), M23_PATH, -T_E_IO);
        g_tfsync_fail_ecode = T_E_ROFS;
        r3 = d9_ring_fsync(l, 0);
        g_tfsync_fail_ecode = 0;
        r4 = d9_ring_fsync(l, 0);
        r5 = d9_ring_fsync(l, 0);
        fs = g_tfsync_seen;
    }
    if (l) loom_unref(l);
    int oc = o ? d9_close(o) : -1;
    m23_end(root);

    TEST_ASSERT(o != NULL, "an open of the file");
    TEST_ASSERT(l != NULL, "loom_create");
    TEST_EXPECT_EQ((u64)(s64)reg, 0ull, "registered with the ring");
    TEST_EXPECT_EQ((u64)r0, 0ull, "CONTROL: before any loss a ring FSYNC hears nothing");
    TEST_EXPECT_EQ((u64)r1, (u64)(s64)-T_E_NOSPC, "after a loss it is told, ENOSPC as it is");
    TEST_EXPECT_EQ((u64)r2, 0ull, "once");
    TEST_EXPECT_EQ((u64)(s64)fo, 0ull, "and the open was caught up: its fsync hears nothing");
    TEST_EXPECT_EQ((u64)r3, (u64)(s64)-T_E_ROFS, "CONTROL: a FSYNC whose Tfsync fails returns that failure");
    TEST_EXPECT_EQ((u64)r4, (u64)(s64)-T_E_IO, "and told nothing: the next FSYNC is told");
    TEST_EXPECT_EQ((u64)r5, 0ull, "once");
    TEST_EXPECT_EQ((u64)fs, 7ull, "every FSYNC and the fsync reached the server");
    TEST_EXPECT_EQ((u64)(s64)oc, 0ull, "the open closes");
}

// Vote M33 (round 8 F1): on a session that stages, a plain walk that lands on a
// plain file asks its generation with one Tgetattr on the new fid; the fid's
// write-behind name and the file locks' are that answer, so the file locks ask
// nothing more, and a server that reports none names the file by its number. The
// control, one variable away (a strict session, which stages nothing): the walk
// asks nothing and names nothing, and the file locks ask, once.
void test_dev9p_m33_plain_walk_names_the_file(void) {
    for (u32 i = 0; i < 3; i++) {
        bool none = i == 1, strict = i == 2;
        struct Spoor *root = strict ? make_open_client_and_root() : m31_root();
        TEST_ASSERT(root != NULL, "root");
        g_ga_valid = none ? P9_GETATTR_BASIC : (P9_GETATTR_BASIC | P9_GETATTR_GEN);
        g_ga_gen   = 0x5au;
        g_tgetattr_mask = 0;
        g_tgetattr_fid  = 0;
        u32 ga0 = g_tgetattr_seen;
        struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
        u32 asked = g_tgetattr_seen - ga0;
        u64 mask  = g_tgetattr_mask;
        u32 gfid  = g_tgetattr_fid;
        u32 wfid  = g_twalk_newfid;
        struct dev9p_priv *op = o ? dev9p_priv_of(o) : NULL;
        u32 ofid  = op ? op->fid : 0;
        u8  wb    = op ? op->wb_name : 0xff;
        u64 wgen  = op ? op->wb_gen : 0;
        u8  ident = op ? __atomic_load_n(&op->lock_ident, __ATOMIC_ACQUIRE) : 0xff;
        u64 lgen  = op ? __atomic_load_n(&op->lock_gen, __ATOMIC_RELAXED) : 0;
        u32 ga1 = g_tgetattr_seen;
        int li  = o ? dev9p.lock_ident(o) : 1;
        u32 lasked = g_tgetattr_seen - ga1;
        g_ga_valid = 0x7ffu;
        int oc = o ? d9_close(o) : -1;
        m23_end(root);

        TEST_ASSERT(o != NULL, "an open through the plain walk");
        TEST_EXPECT_EQ((u64)(s64)li, 0ull, "the file locks' identity");
        if (strict) {
            TEST_EXPECT_EQ((u64)asked, 0ull, "CONTROL: a strict session's walk asks nothing");
            TEST_EXPECT_EQ((u64)wb, (u64)DEV9P_WB_UNASKED, "CONTROL: and names nothing");
            TEST_EXPECT_EQ((u64)lasked, 1ull, "CONTROL: so the file locks ask, once");
        } else {
            TEST_EXPECT_EQ((u64)asked, 1ull, "a walk on a session that stages asks once");
            TEST_ASSERT((mask & P9_GETATTR_GEN) != 0, "for the generation");
            TEST_ASSERT(wfid != 0 && ofid == wfid, "premise: the open keeps the fid its walk bound");
            TEST_EXPECT_EQ((u64)gfid, (u64)wfid, "the Tgetattr asks of that fid, the walk's new one");
            if (none) {
                TEST_EXPECT_EQ((u64)wb, (u64)DEV9P_WB_NONE,
                               "a server that reports none: the number names the file");
                TEST_EXPECT_EQ((u64)ident, (u64)DEV9P_IDENT_NONE, "for the file locks too");
            } else {
                TEST_EXPECT_EQ((u64)wb, (u64)DEV9P_WB_GEN, "the fid is named by the generation");
                TEST_EXPECT_EQ(wgen, 0x5aull, "the file's");
                TEST_EXPECT_EQ((u64)ident, (u64)DEV9P_IDENT_GEN, "the file locks' name is the same");
                TEST_EXPECT_EQ(lgen, 0x5aull, "the same generation");
            }
            TEST_EXPECT_EQ((u64)lasked, 0ull, "and the file locks ask nothing more");
        }
        TEST_EXPECT_EQ((u64)(s64)oc, 0ull, "it closes");
    }
}

// Vote M33 (round 8 F1, the holder): a truncating open through the plain walk
// holds under the generation its walk asked, so a new file at its number, which
// the server names by another generation, holds too. The control, one variable
// away (the server names the same generation): the second create is the same
// file, whose holder refuses it, and it writes through.
void test_dev9p_m33_plain_walked_holder_is_named(void) {
    for (u32 i = 0; i < 2; i++) {
        bool reborn = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        g_ga_valid = P9_GETATTR_BASIC | P9_GETATTR_GEN;
        g_ga_gen   = 0x51u;
        u32 ga0 = g_tgetattr_seen;
        struct Spoor *o = m23_peer(root, 1 | 0x10 /*OWRITE|OTRUNC*/);
        u32 asked = g_tgetattr_seen - ga0;
        g_ga_valid = 0x7ffu;
        struct dev9p_priv *op = o ? dev9p_priv_of(o) : NULL;
        bool e1 = op && op->wb_eligible;
        struct Spoor *f2 = o ? m31_create(root, true, reborn ? 0x52u : 0x51u) : NULL;
        struct dev9p_priv *p2 = f2 ? dev9p_priv_of(f2) : NULL;
        bool e2 = p2 && p2->wb_eligible;
        int c2 = f2 ? d9_close(f2) : -1;
        int oc = o ? d9_close(o) : -1;
        m23_end(root);

        TEST_ASSERT(o != NULL, "a truncating open through the plain walk");
        TEST_EXPECT_EQ((u64)asked, 1ull, "its walk asks the file's generation, once");
        TEST_ASSERT(e1, "it holds");
        TEST_ASSERT(f2 != NULL, "a create at its number");
        if (reborn)
            TEST_ASSERT(e2, "a new file of another generation holds too");
        else
            TEST_ASSERT(!e2, "CONTROL: the same generation is the same file: the create writes through");
        TEST_ASSERT(c2 == 0 && oc == 0, "both close");
    }
}

// Vote M33 (round 8 F1, the legs and the report): an open through the plain walk
// of a new file at a dead holder's number lands nothing of the dead holder's run,
// and is not told the dead file's loss. The dead holder's run goes at its own last
// close. The control, one variable away (the server names the holder's
// generation): the open lands the holder's run, and its fsync is told the loss,
// once.
void test_dev9p_m33_plain_walked_open_skips_a_dead_holder(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 2; i++) {
        bool reborn = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        struct Spoor *f1 = m31_create(root, true, 0x51u);
        wb_wire_reset();
        long w0 = f1 ? dev9p.write(f1, chunk, 256, 0) : -1;
        dev9p_wb_test_loss_gen(fx_client(), M23_PATH, 0x51u, -T_E_IO);   // the holder's file's
        g_ga_valid = P9_GETATTR_BASIC | P9_GETATTR_GEN;
        g_ga_gen   = reborn ? 0x52u : 0x51u;
        struct Spoor *o = f1 ? m23_peer(root, 0 /*OREAD*/) : NULL;
        g_ga_valid = 0x7ffu;
        u32 seen_o = g_twrite_seen;
        int fo1 = o ? dev9p.fsync(o, 0) : 1;
        u32 seen_f = g_twrite_seen;
        int fo2 = o ? dev9p.fsync(o, 0) : 1;
        int oc = o ? d9_close(o) : -1;
        int c1 = f1 ? d9_close(f1) : -1;
        u32 seen_end = g_twrite_seen;
        m23_end(root);

        TEST_ASSERT(f1 && o, "a holder and an open through the plain walk");
        TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
        if (reborn) {
            TEST_EXPECT_EQ((u64)seen_o, 0ull,
                           "the open of a new file at the number lands nothing of the dead holder's");
            TEST_EXPECT_EQ((u64)(s64)fo1, 0ull, "its fsync is not told the dead file's loss");
            TEST_EXPECT_EQ((u64)seen_f, 0ull, "and lands nothing");
            TEST_EXPECT_EQ((u64)seen_end, 1ull, "the dead holder's run goes at its own last close");
        } else {
            TEST_EXPECT_EQ((u64)seen_o, 1ull, "CONTROL: the holder's generation: the open lands its run");
            TEST_EXPECT_EQ((u64)(s64)fo1, (u64)(s64)-T_E_IO, "CONTROL: and its fsync is told the file's loss");
            TEST_EXPECT_EQ((u64)(s64)fo2, 0ull, "CONTROL: once");
            TEST_EXPECT_EQ((u64)seen_end, 1ull, "CONTROL: and nothing is left for the close");
        }
        TEST_ASSERT(oc == 0 && c1 == 0, "both close");
    }
}

// =============================================================================
// M15 audit round 9: votes M34, M34a, M35, M35a, M36 and findings F3, F5, S-15.
// =============================================================================

// Vote M34 (round 9 F1): an open of a deleted file, named by its generation, is
// not served the own pages of the next file at its number: a create there, named
// by another generation, lands its write as an own page, and the first open's
// read goes to the server. The control, one variable away (the first open named
// by the create's generation): it is served the own page, with no Tread.
void test_dev9p_m34_dead_open_no_other_files_own_page(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 2; i++) {
        bool dead = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        g_ga_valid = P9_GETATTR_BASIC | P9_GETATTR_GEN;
        g_ga_gen   = dead ? 0x51u : 0x52u;
        struct Spoor *a = m23_peer(root, 0 /*OREAD*/);
        g_ga_valid = 0x7ffu;
        struct dev9p_priv *ap = a ? dev9p_priv_of(a) : NULL;
        u8  awb  = ap ? ap->wb_name : 0xff;
        u64 agen = ap ? ap->wb_gen : 0;
        struct Spoor *f2 = a ? m31_create(root, true, 0x52u) : NULL;
        struct larder *l = &fx_client()->larder;
        wb_wire_reset();
        long w0  = f2 ? dev9p.write(f2, chunk, 256, 0) : -1;
        u64 own0 = l->page_own_installs;
        int fe   = f2 ? dev9p.fsync(f2, 0) : 1;
        u64 own1 = l->page_own_installs;
        u8 rb[64];
        for (u32 k = 0; k < sizeof(rb); k++) rb[k] = 0;
        u64 tr0 = g_tread_seen;
        long r  = a ? dev9p.read(a, rb, sizeof(rb), 0) : -1;
        u64 tr  = g_tread_seen - tr0;
        bool same = r == (long)sizeof(rb);
        for (u32 k = 0; same && k < sizeof(rb); k++)
            if (rb[k] != chunk[k]) same = false;
        int c2 = f2 ? d9_close(f2) : -1;
        int ca = a ? d9_close(a) : -1;
        larder_destroy(l);
        m23_end(root);

        TEST_ASSERT(a != NULL && f2 != NULL, "an open through the plain walk, and a create at its number");
        TEST_EXPECT_EQ((u64)awb, (u64)DEV9P_WB_GEN, "premise: the first open is named by a generation");
        TEST_EXPECT_EQ(agen, dead ? 0x51ull : 0x52ull, "premise: its file's");
        TEST_EXPECT_EQ((u64)w0, 256ull, "the create's write is held");
        TEST_EXPECT_EQ((u64)(s64)fe, 0ull, "its fsync lands it");
        TEST_EXPECT_EQ(own1 - own0, 1ull, "as an own page");
        if (dead) {
            TEST_EXPECT_EQ((u64)tr, 1ull, "the deleted file's open reads from the server");
            TEST_ASSERT(!same, "and never gets the new file's bytes");
        } else {
            TEST_EXPECT_EQ((u64)tr, 0ull, "CONTROL: the new file's open is served the own page");
            TEST_ASSERT(same, "CONTROL: its bytes");
        }
        TEST_ASSERT(c2 == 0 && ca == 0, "both close");
    }
}

// Vote M34 (round 9 F1, the attributes): an fstat through an open named by one
// generation is not served the Larder's attributes of another at its number: it
// asks the server (which answers a deleted file's fid ESTALE). The control, one
// variable away (the attributes carry the open's generation): it is served.
void test_dev9p_m34_dead_open_no_other_files_attr(void) {
    for (u32 i = 0; i < 2; i++) {
        bool dead = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        g_ga_valid = P9_GETATTR_BASIC | P9_GETATTR_GEN;
        g_ga_gen   = 0x51u;
        struct Spoor *a = m23_peer(root, 0 /*OREAD*/);
        g_ga_valid = 0x7ffu;
        struct larder *l = &fx_client()->larder;
        struct t_stat st = {0};
        st.size     = 0x4242u;
        st.qid_path = M23_PATH;
        u64 gen = dead ? 0x52u : 0x51u;
        larder_attr_install(l, larder_gen_snapshot(l), M23_PATH, 0, &st, &gen);
        u32 ga0 = g_tgetattr_seen;
        struct t_stat out = {0};
        int sr = a ? dev9p.stat_native(a, &out) : -1;
        u32 asked = g_tgetattr_seen - ga0;
        int ca = a ? d9_close(a) : -1;
        larder_destroy(l);
        m23_end(root);

        TEST_ASSERT(a != NULL, "an open through the plain walk, named 0x51");
        TEST_EXPECT_EQ((u64)(s64)sr, 0ull, "its fstat answers");
        if (dead) {
            TEST_EXPECT_EQ((u64)asked, 1ull, "attributes of another generation: it asks the server");
            TEST_ASSERT(out.size != 0x4242u, "and reports the server's answer, not the other file's");
        } else {
            TEST_EXPECT_EQ((u64)asked, 0ull, "CONTROL: its own generation's attributes are served");
            TEST_EXPECT_EQ(out.size, 0x4242ull, "CONTROL: those");
        }
        TEST_EXPECT_EQ((u64)(s64)ca, 0ull, "it closes");
    }
}

// Votes M34 and M34a: a handle with no name (a strict session's plain walk names
// nothing) is served the Larder's attributes by number only when it is a
// directory, so the resolver's per-directory search check stays a cache hit; a
// plain file's asks the server. One variable: the type the walk reports.
void test_dev9p_m34_unnamed_file_misses_m34a_unnamed_dir_by_number(void) {
    for (u32 i = 0; i < 2; i++) {
        bool dir = i == 1;
        struct Spoor *root = make_open_client_and_root();
        TEST_ASSERT(root != NULL, "root");
        __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
        struct Spoor *nc = spoor_clone(root);
        const char *names[1] = { "x" };
        g_twalk_path_ov = M23_PATH;
        g_twalk_type_ov = dir ? P9_QTDIR : 0;
        struct Walkqid *w = nc ? dev9p.walk(root, nc, names, 1) : NULL;
        g_twalk_type_ov = 0;
        bool bound = w && w->nqid == 1;
        if (w) walkqid_free(w);
        if (!bound && nc) { nc->aux = NULL; spoor_unref(nc); nc = NULL; }
        struct dev9p_priv *np = nc ? dev9p_priv_of(nc) : NULL;
        u8 wb = np ? np->wb_name : 0xff;
        u8 qt = nc ? nc->qid.type : 0xff;
        struct larder *l = &fx_client()->larder;
        struct t_stat st = {0};
        st.size     = 0x4242u;
        st.qid_path = M23_PATH;
        u64 gen = 0x52u;
        larder_attr_install(l, larder_gen_snapshot(l), M23_PATH, 0, &st, &gen);
        u32 ga0 = g_tgetattr_seen;
        struct t_stat out = {0};
        int sr = nc ? dev9p.stat_native(nc, &out) : -1;
        u32 asked = g_tgetattr_seen - ga0;
        u32 cl0 = g_clunk_seen;
        if (nc) spoor_clunk(nc);
        if (g_clunk_seen != cl0) (void)p9_client_reader_pump_ready(fx_client());
        larder_destroy(l);
        m23_end(root);

        TEST_ASSERT(nc != NULL, "a plain walk");
        TEST_EXPECT_EQ((u64)wb, (u64)DEV9P_WB_UNASKED, "premise: a strict session names nothing");
        TEST_EXPECT_EQ((u64)qt, dir ? (u64)QTDIR : 0ull, "premise: the type the walk reported");
        TEST_EXPECT_EQ((u64)(s64)sr, 0ull, "the fstat answers");
        if (dir) {
            TEST_EXPECT_EQ((u64)asked, 0ull, "M34a: an unnamed directory is served by number");
            TEST_EXPECT_EQ(out.size, 0x4242ull, "M34a: the Larder's attributes");
        } else {
            TEST_EXPECT_EQ((u64)asked, 1ull, "M34: an unnamed plain file asks the server");
        }
    }
}

// Vote M35 (round 9 F2): an open with no name lands a holder's run through its
// fsync's leg, but takes no refusal from a holder named by a generation, which
// may be a deleted file's: with the file's record evicted between the leg and the
// report, its fsync returns 0. The control, one variable away (the holder named
// by number, its server reporting no generation): the leg's refusal is the
// fsync's answer.
static void wb_evict_the_file(void);

static void m35_evict(void *arg) {
    (void)arg;
    wb_evict_the_file();
}

void test_dev9p_m35_unnamed_leg_takes_no_named_refusal(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 2; i++) {
        bool named = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        struct Spoor *f1 = m31_create(root, named, 0x51u);
        struct dev9p_priv *fp = f1 ? dev9p_priv_of(f1) : NULL;
        bool held = fp && fp->wb_eligible;
        bool hgen = fp && fp->wb_reg.has_gen;
        g_ga_fail_ecode = T_E_IO;
        struct Spoor *o = f1 ? m23_peer(root, 0 /*OREAD*/) : NULL;
        g_ga_fail_ecode = 0;
        struct dev9p_priv *op = o ? dev9p_priv_of(o) : NULL;
        u8 wb = op ? op->wb_name : 0xff;
        wb_wire_reset();
        long w0 = f1 ? dev9p.write(f1, chunk, 256, 0) : -1;
        g_twrite_fail_ecode = T_E_IO;
        dev9p_wb_test_window(DEV9P_WINDOW_REPORT, m35_evict, NULL);
        int fo = o ? dev9p.fsync(o, 0) : 1;
        dev9p_wb_test_window(DEV9P_WINDOW_REPORT, NULL, NULL);
        g_twrite_fail_ecode = 0;
        u32 seen = g_twrite_seen;
        int oc = o ? d9_close(o) : -1;
        int c1 = f1 ? d9_close(f1) : -1;
        m23_end(root);

        TEST_ASSERT(f1 != NULL && o != NULL, "a holder and an open through the plain walk");
        TEST_ASSERT(held, "premise: the create holds");
        TEST_ASSERT(hgen == named, "premise: named by a generation, or (control) by number");
        TEST_EXPECT_EQ((u64)wb, (u64)DEV9P_WB_FAILED, "premise: the open's Tgetattr failed: it has no name");
        TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
        TEST_EXPECT_EQ((u64)seen, 1ull, "the unnamed open's fsync's leg flushed the holder's run");
        if (named)
            TEST_EXPECT_EQ((u64)(s64)fo, 0ull,
                           "it takes no refusal from a holder named by a generation");
        else
            TEST_EXPECT_EQ((u64)(s64)fo, (u64)(s64)-T_E_IO,
                           "CONTROL: a holder named by number: the leg's refusal is the fsync's answer");
        TEST_EXPECT_EQ((u64)(s64)oc, 0ull, "the open closes");
        TEST_EXPECT_EQ((u64)(s64)c1, (u64)(s64)-T_E_IO, "the holder keeps its latch for its own close");
    }
}

// Vote M35a: a change through an open with no name stops every holder at its
// number staging, since any may be its own file's: a FAILED open's wstat lands a
// holder's run, named by a generation, and drops its anchor. The control, one
// variable away (the changing open named by another generation): the holder is
// another file's, and nothing lands or stops.
void test_dev9p_m35a_unnamed_change_stops_the_holder(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 2; i++) {
        bool unnamed = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        struct Spoor *f1 = m31_create(root, true, 0x51u);
        struct Spoor *o = NULL;
        if (f1 && unnamed) {
            g_ga_fail_ecode = T_E_IO;
            o = m23_peer(root, 1 /*OWRITE*/);
            g_ga_fail_ecode = 0;
        } else if (f1) {
            g_ga_valid = P9_GETATTR_BASIC | P9_GETATTR_GEN;
            g_ga_gen   = 0x52u;
            o = m23_peer(root, 1 /*OWRITE*/);
            g_ga_valid = 0x7ffu;
        }
        struct dev9p_priv *op = o ? dev9p_priv_of(o) : NULL;
        u8 wb = op ? op->wb_name : 0xff;
        wb_wire_reset();
        long w0 = f1 ? dev9p.write(f1, chunk, 256, 0) : -1;
        int  sr = o ? dev9p.wstat_native(o, T_WSTAT_MODE, 0600u, 0, 0, 0, NULL) : -1;
        u32 seen = g_twrite_seen;
        bool known = m23_known(f1);
        int oc = o ? d9_close(o) : -1;
        int c1 = f1 ? d9_close(f1) : -1;
        m23_end(root);

        TEST_ASSERT(f1 != NULL && o != NULL, "a holder and a second open");
        TEST_EXPECT_EQ((u64)wb, unnamed ? (u64)DEV9P_WB_FAILED : (u64)DEV9P_WB_GEN,
                       "premise: the second open is unnamed, or (control) named 0x52");
        TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
        TEST_EXPECT_EQ((u64)(s64)sr, 0ull, "the wstat answers");
        if (unnamed) {
            TEST_EXPECT_EQ((u64)seen, 1ull, "the unnamed open's change lands the holder's run");
            TEST_ASSERT(!known, "and stops the holder staging, though a generation names it");
        } else {
            TEST_EXPECT_EQ((u64)seen, 0ull, "CONTROL: another generation's change lands nothing");
            TEST_ASSERT(known, "CONTROL: and the holder goes on staging");
        }
        TEST_ASSERT(oc == 0 && c1 == 0, "both close");
    }
}

// Round 9 S-15: a leg by number visits every holder at the number, not only the
// first it finds: a dead file's holder registered after the live one's stands
// ahead of it, and an open with no name lands both runs before its read. The
// control, one variable away (the reading open named by the live file's
// generation): its leg reaches the live holder alone. Round 10 F3: the shape S-15
// was -- the entry ahead holds nothing, and the leg still lands the live run.
void test_dev9p_s15_unnamed_leg_visits_every_holder(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 3; i++) {
        bool unnamed = i != 1;
        bool idle    = i == 2;      // the dead holder ahead stages nothing
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        struct Spoor *live = m31_create(root, true, 0x52u);
        struct Spoor *dead = live ? m31_create(root, true, 0x51u) : NULL;
        struct dev9p_priv *lp = live ? dev9p_priv_of(live) : NULL;
        struct dev9p_priv *dp = dead ? dev9p_priv_of(dead) : NULL;
        bool both = lp && dp && lp->wb_eligible && dp->wb_eligible;
        struct Spoor *o = NULL;
        if (both && unnamed) {
            g_ga_fail_ecode = T_E_IO;
            o = m23_peer(root, 0 /*OREAD*/);
            g_ga_fail_ecode = 0;
        } else if (both) {
            g_ga_valid = P9_GETATTR_BASIC | P9_GETATTR_GEN;
            g_ga_gen   = 0x52u;
            o = m23_peer(root, 0 /*OREAD*/);
            g_ga_valid = 0x7ffu;
        }
        wb_wire_reset();
        long wl = live ? dev9p.write(live, chunk, 256, 0) : -1;
        long wd = 0;
        if (!idle) wd = dead ? dev9p.write(dead, chunk + 256, 256, 0) : -1;
        u8 rb[16];
        long r = o ? dev9p.read(o, rb, sizeof(rb), 0) : -1;
        u32 seen = g_twrite_seen;
        u32 lleft = lp ? lp->wb_len : 0xffffffffu;
        int oc = o ? d9_close(o) : -1;
        int cd = dead ? d9_close(dead) : -1;
        int cl = live ? d9_close(live) : -1;
        m23_end(root);

        TEST_ASSERT(both, "premise: two holders at one number, of two generations");
        TEST_ASSERT(o != NULL, "a reading open");
        TEST_ASSERT(wl == 256 && wd == (idle ? 0 : 256), "the writes are held");
        TEST_ASSERT(r >= 0, "the read answers");
        TEST_EXPECT_EQ((u64)lleft, 0ull, "the live holder's run landed before the read");
        if (idle)
            TEST_EXPECT_EQ((u64)seen, 1ull, "an idle entry ahead does not end the leg: the live run lands");
        else if (unnamed)
            TEST_EXPECT_EQ((u64)seen, 2ull, "an unnamed open's leg lands both holders' runs");
        else
            TEST_EXPECT_EQ((u64)seen, 1ull, "CONTROL: an open named by the live file's generation lands its run alone");
        TEST_ASSERT(oc == 0 && cd == 0 && cl == 0, "all close");
    }
}

// Round 9 F3 (ARCH 8.8.3): a caught note during the plain walk's Tgetattr fails
// the walk with EINTR and clunks the fid it bound, as every wait in a call ends
// on a note. The control, one variable away (no mark: the server's own EINTR is a
// refusal): the walk succeeds, and the open has no name.
void test_dev9p_f3_plain_walk_note_fails_the_walk(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t != NULL && !t->note_call_unwound, "a test thread's call has no mark");
    for (u32 i = 0; i < 2; i++) {
        bool noted = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        struct Spoor *nc = spoor_clone(root);
        TEST_ASSERT(nc != NULL, "a clone to walk into");
        const char *names[1] = { "wbfile" };
        g_twalk_path_ov = M23_PATH;
        g_ga_fail_ecode = P9_E_INTR;
        u32 cl0 = g_clunk_seen;
        u32 ga0 = g_tgetattr_seen;
        t->walk_errno = 0;
        if (noted) t->note_call_unwound = true;        // what an unwind leaves
        struct Walkqid *w = dev9p.walk(root, nc, names, 1);
        t->note_call_unwound = false;                  // what the EL0-return tail clears
        g_ga_fail_ecode = 0;
        u16 werr = t->walk_errno;
        t->walk_errno = 0;
        u32 asked   = g_tgetattr_seen - ga0;
        u32 clunked = g_clunk_seen - cl0;
        bool bound = w && w->nqid == 1;
        if (w) walkqid_free(w);
        struct dev9p_priv *np = bound ? dev9p_priv_of(nc) : NULL;
        u8 wb = np ? np->wb_name : 0xff;
        if (clunked) (void)p9_client_reader_pump_ready(fx_client());
        u32 cl1 = g_clunk_seen;
        if (bound) spoor_clunk(nc);
        else { nc->aux = NULL; spoor_unref(nc); }
        if (g_clunk_seen != cl1) (void)p9_client_reader_pump_ready(fx_client());
        m23_end(root);

        TEST_EXPECT_EQ((u64)asked, 1ull, "the plain walk asked its Tgetattr");
        if (noted) {
            TEST_ASSERT(!bound, "a caught note during it fails the walk");
            TEST_EXPECT_EQ((u64)werr, (u64)T_E_INTR, "with EINTR");
            TEST_EXPECT_EQ((u64)clunked, 1ull, "and the fid it bound is clunked");
        } else {
            TEST_ASSERT(bound, "CONTROL: the server's EINTR is a refusal: the walk succeeds");
            TEST_EXPECT_EQ((u64)wb, (u64)DEV9P_WB_FAILED, "CONTROL: and the open has no name");
            TEST_EXPECT_EQ((u64)werr, 0ull, "CONTROL: no reason recorded");
        }
    }
}

// Vote M36: the plain walk's one Tgetattr asks the basic attributes with the
// generation, and its reply fills the Larder, so an fstat through the walked open
// is served with no second Tgetattr. Two arms one variable from it fill nothing,
// and the fstat asks: the reply leaves the basic attributes out of `valid`, or it
// names another file than the one the walk bound (the install's guard). Round 10
// F4: a change to the file while the Tgetattr is on the wire -- the reply predates
// it, and the sequence taken before the ask skips its install.
void test_dev9p_m36_plain_walk_fills_the_larder(void) {
    for (u32 i = 0; i < 4; i++) {
        bool filled = i == 0, other = i == 2, raced = i == 3;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        g_ga_valid = (filled || other || raced) ? (P9_GETATTR_BASIC | P9_GETATTR_GEN)
                                                : P9_GETATTR_GEN;
        g_ga_gen   = 0x5au;
        g_ga_path  = other ? 0x33u : M23_PATH;
        g_tgetattr_mask = 0;
        g_ga_event_path = raced ? M23_PATH : 0;
        u32 ga0 = g_tgetattr_seen;
        struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
        u64 ev_left = g_ga_event_path;
        g_ga_event_path = 0;
        u64 mask   = g_tgetattr_mask;
        u32 walked = g_tgetattr_seen - ga0;
        struct dev9p_priv *op = o ? dev9p_priv_of(o) : NULL;
        u8 wb = op ? op->wb_name : 0xff;
        g_ga_valid = P9_GETATTR_BASIC | P9_GETATTR_GEN;   // the fstat's own ask, if any, in full
        struct t_stat st = {0};
        int sr = o ? dev9p.stat_native(o, &st) : -1;
        u32 all = g_tgetattr_seen - ga0;
        g_ga_valid = 0x7ffu;
        g_ga_path  = 0x33u;
        int oc = o ? d9_close(o) : -1;
        larder_destroy(&fx_client()->larder);
        m23_end(root);

        TEST_ASSERT(o != NULL, "an open through the plain walk");
        TEST_EXPECT_EQ(ev_left, 0ull, "premise: an armed change landed during the walk's Tgetattr");
        TEST_EXPECT_EQ((u64)walked, 1ull, "the walk asks once");
        TEST_EXPECT_EQ(mask, (u64)(P9_GETATTR_BASIC | P9_GETATTR_GEN),
                       "for the basic attributes and the generation together");
        TEST_EXPECT_EQ((u64)wb, (u64)DEV9P_WB_GEN, "the answer names the open");
        TEST_EXPECT_EQ((u64)(s64)sr, 0ull, "its fstat answers");
        TEST_EXPECT_EQ(st.size, 0x100ull, "the server's size");
        if (filled)
            TEST_EXPECT_EQ((u64)all, 1ull, "and is served: one Tgetattr in all");
        else if (other)
            TEST_EXPECT_EQ((u64)all, 2ull, "a reply naming another file fills nothing: the fstat asks");
        else if (raced)
            TEST_EXPECT_EQ((u64)all, 2ull,
                           "a change during the walk's Tgetattr: its reply fills nothing, the fstat asks");
        else
            TEST_EXPECT_EQ((u64)all, 2ull, "CONTROL: a reply without the basic attributes fills nothing: the fstat asks");
        TEST_EXPECT_EQ((u64)(s64)oc, 0ull, "it closes");
    }
}

// Vote M33 (round 9 F5): a plain walk names plain files only; one that lands on a
// directory asks nothing. The control, one variable away (the walk reports a
// plain file): it asks once.
void test_dev9p_m33_plain_walk_to_a_dir_asks_nothing(void) {
    for (u32 i = 0; i < 2; i++) {
        bool dir = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        struct Spoor *nc = spoor_clone(root);
        TEST_ASSERT(nc != NULL, "a clone to walk into");
        const char *names[1] = { "wbfile" };
        g_twalk_path_ov = M23_PATH;
        g_twalk_type_ov = dir ? P9_QTDIR : 0;
        u32 ga0 = g_tgetattr_seen;
        struct Walkqid *w = dev9p.walk(root, nc, names, 1);
        u32 asked = g_tgetattr_seen - ga0;
        g_twalk_type_ov = 0;
        bool bound = w && w->nqid == 1;
        if (w) walkqid_free(w);
        struct dev9p_priv *np = bound ? dev9p_priv_of(nc) : NULL;
        u8 wb = np ? np->wb_name : 0xff;
        u32 cl0 = g_clunk_seen;
        if (bound) spoor_clunk(nc);
        else { nc->aux = NULL; spoor_unref(nc); }
        if (g_clunk_seen != cl0) (void)p9_client_reader_pump_ready(fx_client());
        m23_end(root);

        TEST_ASSERT(bound, "the walk binds");
        if (dir) {
            TEST_EXPECT_EQ((u64)asked, 0ull, "a walk that lands on a directory asks nothing");
            TEST_EXPECT_EQ((u64)wb, (u64)DEV9P_WB_UNASKED, "and names nothing");
        } else {
            TEST_EXPECT_EQ((u64)asked, 1ull, "CONTROL: a plain file's walk asks once");
            TEST_EXPECT_EQ((u64)wb, (u64)DEV9P_WB_NONE, "CONTROL: and names it (by number, this server)");
        }
    }
}

// Vote M33 (round 8 S-8): a clone that walks no name names its source's file, so
// an open through it, of a new file at a dead holder's number, lands nothing of
// the dead holder's run. The control, one variable away (the source is named by
// the holder's generation): the clone's open lands the run.
void test_dev9p_m33_clone_keeps_the_name(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 2; i++) {
        bool reborn = i == 0;
        u64 gen = reborn ? 0x52u : 0x51u;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        struct Spoor *f1 = m31_create(root, true, 0x51u);
        g_ga_gen = gen;
        struct Spoor *nav = f1 ? m27_nav(root, true) : NULL;   // named by the walk's answer
        wb_wire_reset();
        long w0 = f1 ? dev9p.write(f1, chunk, 256, 0) : -1;
        struct Spoor *cl = nav ? spoor_clone(nav) : NULL;
        struct Walkqid *w = cl ? dev9p.walk(nav, cl, NULL, 0) : NULL;
        bool bound = w && w->nqid == 0 && dev9p_priv_of(cl) != dev9p_priv_of(nav);
        if (w) walkqid_free(w);
        if (cl && !bound) {
            cl->aux = NULL;                 // unbound, the clone shares nav's priv
            spoor_unref(cl);
            cl = NULL;
        }
        struct dev9p_priv *cp = cl ? dev9p_priv_of(cl) : NULL;
        bool kept = cp && cp->wb_name == DEV9P_WB_GEN && cp->wb_gen == gen;
        g_tlopen_path_ov = M23_PATH;
        struct Spoor *o = cl ? dev9p.open(cl, 0 /*OREAD*/) : NULL;
        if (cl && !o) spoor_clunk(cl);
        u32 seen_o = g_twrite_seen;
        int oc = o ? d9_close(o) : -1;
        if (nav) lk_drop(nav);
        int c1 = f1 ? d9_close(f1) : -1;
        u32 seen_end = g_twrite_seen;
        m23_end(root);

        TEST_ASSERT(f1 && nav, "a holder and a navigation handle on its number");
        TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
        TEST_ASSERT(o != NULL, "an open through a clone of the handle");
        if (reborn) {
            TEST_EXPECT_EQ((u64)seen_o, 0ull, "the clone's open lands nothing of the dead holder's");
            TEST_ASSERT(kept, "the clone names its source's file");
            TEST_EXPECT_EQ((u64)seen_end, 1ull, "the dead holder's run goes at its own last close");
        } else {
            TEST_EXPECT_EQ((u64)seen_o, 1ull, "CONTROL: the holder's generation: the clone's open lands its run");
            TEST_ASSERT(kept, "CONTROL: the clone names its source's file");
            TEST_EXPECT_EQ((u64)seen_end, 1ull, "CONTROL: and nothing is left for the close");
        }
        TEST_ASSERT(oc == 0 && c1 == 0, "both close");
    }
}

// Vote M33: an open whose walk could not learn its file's generation has no name:
// a truncating one does not hold, and writes through, and it is told only what is
// lost after it was made, by its number. The control, one variable away (the
// Tgetattr is answered): the open holds and stages, and is told the file's loss
// from before it, which nobody heard, then the one after.
void test_dev9p_m33_unnamed_open_writes_through(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 2; i++) {
        bool failed = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        dev9p_wb_test_loss_gen(fx_client(), M23_PATH, 0x51u, -T_E_IO);   // before the open, unheard
        g_ga_valid = P9_GETATTR_BASIC | P9_GETATTR_GEN;
        g_ga_gen   = 0x51u;
        g_ga_fail_ecode = failed ? (u32)T_E_IO : 0u;
        u32 ga0 = g_tgetattr_seen;
        struct Spoor *o = m23_peer(root, 1 | 0x10 /*OWRITE|OTRUNC*/);
        g_ga_fail_ecode = 0;
        g_ga_valid = 0x7ffu;
        u32 asked = g_tgetattr_seen - ga0;
        struct dev9p_priv *op = o ? dev9p_priv_of(o) : NULL;
        bool e = op && op->wb_eligible;
        u8  wb = op ? op->wb_name : 0xff;
        wb_wire_reset();
        long w0 = o ? dev9p.write(o, chunk, 256, 0) : -1;
        u32 seen = g_twrite_seen;
        int f1 = o ? dev9p.fsync(o, 0) : 1;
        dev9p_wb_test_loss_gen(fx_client(), M23_PATH, 0x51u, -T_E_NOSPC);   // after it
        int f2 = o ? dev9p.fsync(o, 0) : 1;
        int f3 = o ? dev9p.fsync(o, 0) : 1;
        int oc = o ? d9_close(o) : -1;
        m23_end(root);

        TEST_ASSERT(o != NULL, "a truncating open through the plain walk");
        TEST_EXPECT_EQ((u64)asked, 1ull, "its walk asked the generation");
        TEST_EXPECT_EQ((u64)w0, 256ull, "its write is taken");
        if (failed) {
            TEST_EXPECT_EQ((u64)wb, (u64)DEV9P_WB_FAILED, "the Tgetattr failed: it has no name");
            TEST_ASSERT(!e, "it does not hold");
            TEST_EXPECT_EQ((u64)seen, 1ull, "its write goes through");
            TEST_EXPECT_EQ((u64)(s64)f1, 0ull, "a loss from before it is not told to it");
            TEST_EXPECT_EQ((u64)(s64)f2, (u64)(s64)-T_E_NOSPC, "one after it is, ENOSPC as it is");
            TEST_EXPECT_EQ((u64)(s64)f3, 0ull, "once");
        } else {
            TEST_ASSERT(e, "CONTROL: answered, it holds");
            TEST_EXPECT_EQ((u64)seen, 0ull, "CONTROL: and stages");
            TEST_EXPECT_EQ((u64)(s64)f1, (u64)(s64)-T_E_IO,
                           "CONTROL: it is told the loss from before it, which nobody heard");
            TEST_EXPECT_EQ((u64)(s64)f2, (u64)(s64)-T_E_NOSPC, "CONTROL: then the one after");
            TEST_EXPECT_EQ((u64)(s64)f3, 0ull, "CONTROL: once");
        }
        TEST_EXPECT_EQ((u64)(s64)oc, 0ull, "it closes");
    }
}

// Round 8 F2 (vote M33): an open's name is fixed where it is made. One whose walk
// could not learn its file's generation goes by its number, and the generation the
// file locks learn later does not change that: a loss of another generation,
// recorded after the open, is still told to it. The control, one variable away (no
// lock call): the same loss is told.
void test_dev9p_m33_the_name_does_not_move(void) {
    for (u32 i = 0; i < 2; i++) {
        bool locked = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        g_ga_valid = P9_GETATTR_BASIC | P9_GETATTR_GEN;
        g_ga_gen   = 0x51u;
        g_ga_fail_ecode = T_E_IO;
        struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
        g_ga_fail_ecode = 0;
        struct dev9p_priv *op = o ? dev9p_priv_of(o) : NULL;
        bool unnamed = op && op->wb_name == DEV9P_WB_FAILED;
        int li = (o && locked) ? dev9p.lock_ident(o) : 0;
        u8 ident = op ? __atomic_load_n(&op->lock_ident, __ATOMIC_ACQUIRE) : 0xff;
        g_ga_valid = 0x7ffu;
        dev9p_wb_test_loss_gen(fx_client(), M23_PATH, 0x50u, -T_E_IO);   // after the open
        int f1 = o ? dev9p.fsync(o, 0) : 1;
        int f2 = o ? dev9p.fsync(o, 0) : 1;
        int oc = o ? d9_close(o) : -1;
        m23_end(root);

        TEST_ASSERT(o != NULL, "an open through the plain walk");
        TEST_ASSERT(unnamed, "whose Tgetattr failed: it has no name");
        if (locked) {
            TEST_EXPECT_EQ((u64)(s64)li, 0ull, "the file locks learn the generation later");
            TEST_EXPECT_EQ((u64)ident, (u64)DEV9P_IDENT_GEN, "premise: the file locks know it");
            TEST_EXPECT_EQ((u64)(s64)f1, (u64)(s64)-T_E_IO,
                           "its report still goes by its number: it is told the loss after it");
        } else {
            TEST_EXPECT_EQ((u64)ident, (u64)DEV9P_IDENT_UNKNOWN, "CONTROL: no lock call: the file locks know nothing");
            TEST_EXPECT_EQ((u64)(s64)f1, (u64)(s64)-T_E_IO, "CONTROL: it is told the loss after it, by its number");
        }
        TEST_EXPECT_EQ((u64)(s64)f2, 0ull, "once");
        TEST_EXPECT_EQ((u64)(s64)oc, 0ull, "it closes");
    }
}

// Vote M31 (round 8 F4): a name without a generation is the file whatever its
// generation: a holder the server named by none has its run landed by the leg of
// an open named by a generation that is not zero. The control, one variable away
// (the holder is named by another generation): the leg lands nothing.
void test_dev9p_m31_a_generation_leg_lands_a_numbered_holder(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 2; i++) {
        bool numbered = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        struct Spoor *f1 = m31_create(root, !numbered, 0x51u);
        struct dev9p_priv *p1 = f1 ? dev9p_priv_of(f1) : NULL;
        bool e1 = p1 && p1->wb_eligible;
        wb_wire_reset();
        long w0 = f1 ? dev9p.write(f1, chunk, 256, 0) : -1;
        struct Spoor *n = f1 ? m31_peer(root, 0x5au) : NULL;
        u32 seen_n = g_twrite_seen;
        int ncl = n ? d9_close(n) : -1;
        int c1 = f1 ? d9_close(f1) : -1;
        u32 seen_end = g_twrite_seen;
        m23_end(root);

        TEST_ASSERT(f1 && n, "a holder and an open named by generation 0x5a");
        TEST_ASSERT(e1, "the holder holds");
        TEST_EXPECT_EQ((u64)w0, 256ull, "its write is held");
        if (numbered)
            TEST_EXPECT_EQ((u64)seen_n, 1ull,
                           "a holder named by its number alone: the open's leg lands its run");
        else
            TEST_EXPECT_EQ((u64)seen_n, 0ull, "CONTROL: a holder of another generation: the leg lands nothing");
        TEST_EXPECT_EQ((u64)seen_end, 1ull, "one Twrite in all");
        TEST_ASSERT(ncl == 0 && c1 == 0, "both close");
    }
}

// Votes M32, M31 (round 8 F4): a ring FSYNC is told its own file's losses by the
// name its open was made with: a deleted file's at the same number, of another
// generation, is not told. The control, one variable away (the loss is of the
// open's generation): the same FSYNC is told, once.
void test_dev9p_m32_ring_fsync_names_the_file(void) {
    for (u32 i = 0; i < 2; i++) {
        bool other = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        struct Spoor *o = m31_peer(root, 0x51u);
        struct dev9p_priv *op = o ? dev9p_priv_of(o) : NULL;
        bool named = op && op->wb_name == DEV9P_WB_GEN && op->wb_gen == 0x51u;
        struct Loom *l = o ? loom_create(8, 16, false) : NULL;
        int reg = -1;
        if (l) {
            rights_t rt = RIGHT_READ;
            spoor_ref(o);                         // the table adopts this one
            reg = loom_register_handles(l, &o, &rt, 1);
            if (reg != 0) spoor_clunk(o);
        }
        s64 r1 = 1, r2 = 1;
        if (reg == 0) {
            dev9p_wb_test_loss_gen(fx_client(), M23_PATH, other ? 0x52u : 0x51u, -T_E_IO);
            r1 = d9_ring_fsync(l, 0);
            r2 = d9_ring_fsync(l, 0);
        }
        if (l) loom_unref(l);
        int oc = o ? d9_close(o) : -1;
        m23_end(root);

        TEST_ASSERT(o != NULL, "an open of the file through the walk that asks its generation");
        TEST_ASSERT(named, "named by the walk's generation");
        TEST_ASSERT(l != NULL, "loom_create");
        TEST_EXPECT_EQ((u64)(s64)reg, 0ull, "registered with the ring");
        if (other) {
            TEST_EXPECT_EQ((u64)r1, 0ull, "a deleted file's loss at its number is not told to its ring FSYNC");
        } else {
            TEST_EXPECT_EQ((u64)r1, (u64)(s64)-T_E_IO, "CONTROL: its own file's loss is told");
            TEST_EXPECT_EQ((u64)r2, 0ull, "CONTROL: once");
        }
        TEST_EXPECT_EQ((u64)(s64)oc, 0ull, "the open closes");
    }
}

// Vote M28 through the syscall: a last close whose run the server refuses for space
// returns ENOSPC or EDQUOT as it is, and the fd is closed either way. The control,
// one variable away (the refusal's errno): any other refusal is EIO.
void test_dev9p_m28_sys_close_passes_space_errnos(void) {
    static const u32 ec[3]   = { T_E_NOSPC, T_E_DQUOT, T_E_ACCES };
    static const s64 want[3] = { -T_E_NOSPC, -T_E_DQUOT, -T_E_IO };
    static const char *const what[3] = {
        "ENOSPC as it is", "EDQUOT as it is", "CONTROL: another refusal is EIO",
    };
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 3; i++) {
        struct Spoor *root = NULL;
        struct Spoor *f = wb_make_created(&root);
        TEST_ASSERT(f != NULL, "create");
        struct Proc *p = proc_alloc();
        hidx_t fd = p ? handle_alloc(p, KOBJ_SPOOR, RIGHT_WRITE, f) : -1;
        if (fd < 0) spoor_clunk(f);              // the slot did not take the reference
        wb_wire_reset();
        long w0 = fd >= 0 ? dev9p.write(f, chunk, 256, 0) : -1;
        g_twrite_fail_ecode = ec[i];
        s64 rc  = fd >= 0 ? sys_close_for_test(p, (u64)fd) : 1;
        u32 seen = g_twrite_seen;
        g_twrite_fail_ecode = 0;
        s64 rc2 = fd >= 0 ? sys_close_for_test(p, (u64)fd) : 1;
        if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); }
        m23_end(root);

        TEST_ASSERT(p != NULL && fd >= 0, "a Proc holding the created file");
        TEST_EXPECT_EQ((u64)w0, 256ull, "its write is held");
        TEST_EXPECT_EQ((u64)rc, (u64)want[i], what[i]);
        TEST_EXPECT_EQ((u64)seen, 1ull, "the close sent the run");
        TEST_EXPECT_EQ((u64)rc2, (u64)(s64)-T_E_BADF, "and the fd is closed");
    }
}

// Vote M28: EDQUOT, the other space errno, passes as it is wherever ENOSPC does:
// through a peer's leg, a third open told by the record, the holder's latch on its
// write and fsync, and its last close.
void test_dev9p_m28_edquot_through_the_leg_and_the_latch(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    struct Spoor *q = m23_peer(root, 0 /*OREAD*/);
    wb_wire_reset();
    long w0 = dev9p.write(f, chunk, 256, 0);
    g_twrite_fail_ecode = T_E_DQUOT;
    int  fo = o ? dev9p.fsync(o, 0) : 1;
    int  fq = q ? dev9p.fsync(q, 0) : 1;
    long we = dev9p.write(f, chunk + 256, 256, 256);
    int  fh = dev9p.fsync(f, 0);
    u32  seen = g_twrite_seen;
    int  oc = o ? d9_close(o) : -1, qc = q ? d9_close(q) : -1;
    int  hc = d9_close(f);
    m23_end(root);

    TEST_ASSERT(o && q, "two peers");
    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)(s64)fo, (u64)(s64)-T_E_DQUOT, "the peer's leg meets the refusal: EDQUOT as it is");
    TEST_EXPECT_EQ((u64)seen, 1ull, "one Twrite: the refused run");
    TEST_EXPECT_EQ((u64)(s64)fq, (u64)(s64)-T_E_DQUOT, "a third open is told by the record, EDQUOT");
    TEST_EXPECT_EQ((u64)(s64)we, (u64)(s64)-T_E_DQUOT, "the holder's write reports its latch, EDQUOT");
    TEST_EXPECT_EQ((u64)(s64)fh, (u64)(s64)-T_E_DQUOT, "and so does its fsync");
    TEST_EXPECT_EQ((u64)(s64)hc, (u64)(s64)-T_E_DQUOT, "and its last close");
    TEST_ASSERT(oc == 0 && qc == 0, "both peers close");
}

// Vote M26: every Loom registration pins the file until its drops are done, the
// holder's own included: its own run lands under the pin, released after.
void test_dev9p_m26_holder_loom_registration_pins(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    wb_wire_reset();
    long w0 = dev9p.write(f, chunk, 256, 0);
    m24_probe_on();
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    spoor_ref(f);                                 // the table adopts this one
    int reg = loom_register_handles(l, &f, &rt, 1);
    if (reg != 0) spoor_clunk(f);
    u32 p1 = dev9p_wb_pins(fx_client(), M23_PATH);
    g_m24_probe = false;
    u32 n   = g_m24_log_n;
    u8  ty0 = g_m24_type[0];
    u32 pn0 = g_m24_pins[0];
    loom_unref(l);
    int fcc = d9_close(f);
    m23_end(root);

    TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
    TEST_EXPECT_EQ((u64)(s64)reg, 0ull, "its registration succeeds");
    TEST_EXPECT_EQ((u64)n, 1ull, "one wire operation: its run's Twrite");
    TEST_ASSERT(ty0 == P9_TWRITE && pn0 == 1, "the holder's own run lands under its registration's pin");
    TEST_EXPECT_EQ((u64)p1, 0ull, "released once its drops are done");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder closes");
}

// Vote M29: a mapping made through an open that can stage is its own private
// Image, never shared: its pages would fill through that open's read, which
// serves bytes the server may yet refuse. A peer's mapping misses it and is
// shared as before (the control, one variable away: the same file through an
// open that cannot stage).
static struct Proc *m29_proc(void) {
    struct Proc *p = proc_alloc();
    if (p) p->territory = territory_alloc();
    return p;
}

static s64 m29_map(struct Proc *p, struct Spoor *s) {
    if (!p || !p->territory || !s) return 0;
    spoor_ref(s);
    hidx_t fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, s);
    if (fd < 0) { spoor_clunk(s); return 0; }
    return sys_mmap_file_for_proc(p, (u64)fd, PAGE_SIZE, false, 0);
}

static void m29_proc_end(struct Proc *p) {
    if (!p) return;
    vma_drain(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// Dev.stored, which lets a read of the user's go on after a short count: yes for a
// plain file of a server that versions content, and for nothing else such a server or
// another has. A terminal behind ptyfs is a seekable dev9p file that may hold a read.
void test_dev9p_stored_is_a_plain_versioned_file(void) {
    struct Spoor *root = NULL;
    struct Spoor *f    = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    bool was = __atomic_load_n(&fx_client()->cacheable, __ATOMIC_RELAXED);
    const u8 type = f->qid.type;
    bool r[2][3];
    for (u32 on = 0; on < 2; on++) {
        __atomic_store_n(&fx_client()->cacheable, on != 0, __ATOMIC_RELAXED);
        r[on][0] = dev9p.stored(f);
        f->qid.type = QTPOLL;
        r[on][1] = dev9p.stored(f);
        f->qid.type = type;
        r[on][2] = dev9p.stored(root);
    }
    __atomic_store_n(&fx_client()->cacheable, was, __ATOMIC_RELAXED);
    int fc = d9_close(f);
    m23_end(root);

    TEST_EXPECT_EQ(type, QTFILE, "a plain file");
    TEST_ASSERT(r[1][0], "of a server that versions content is stored");
    TEST_ASSERT(!r[0][0], "of any other it is not known to be");
    TEST_ASSERT(!r[0][1] && !r[1][1], "a conversation never is");
    TEST_ASSERT(!r[0][2] && !r[1][2], "nor is a directory");
    TEST_EXPECT_EQ(fc, 0, "close");
}

// A program that has run leaves an idle image, which has the file open; the server keeps the
// bytes of a removed file for as long. The image goes with the name, by unlink and by a
// rename over it, and stays where the server refuses.
void test_dev9p_a_removed_files_image_goes(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    (void)image_cache_evict_idle_for_test();
    struct larder *l = &fx_client()->larder;
    static const char name[] = "wbfile";
    int  live[2][3] = { { -1, -1, -1 }, { -1, -1, -1 } };
    u32  clunks[2]  = { 0, 0 };
    s64  rc[2][2]   = { { 0, 0 }, { 0, 0 } };
    bool same = true;
    const bool was = __atomic_load_n(&fx_client()->cacheable, __ATOMIC_RELAXED);
    for (u32 ren = 0; ren < 2; ren++) {
        struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
        if (!o) break;
        same = same && o->qid.path == M23_PATH && o->devno == fx_client()->spoor_devno;
        // Only what a server versions is kept as an image; the open above has its own fid.
        __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
        struct Burrow *b = image_lookup_or_create(o, 0, PAGE_SIZE, /*exec=*/true, PAGE_SIZE, NULL, false);
        __atomic_store_n(&fx_client()->cacheable, was, __ATOMIC_RELAXED);
        if (b) burrow_unref(b);
        else   spoor_clunk(o);
        live[ren][0] = image_cache_live_count_for_test();
        larder_dentry_install(l, larder_gen_snapshot(l), root->qid.path, name, sizeof(name) - 1,
                              M23_PATH, /*negative=*/false);
        g_unlinkat_fail_ecode = g_renameat_fail_ecode = 13;
        rc[ren][0]   = ren ? dev9p.rename(root, "new", root, name) : dev9p.unlink(root, name, 0u);
        live[ren][1] = image_cache_live_count_for_test();
        g_unlinkat_fail_ecode = g_renameat_fail_ecode = 0;
        u32 seen     = g_clunk_seen;
        rc[ren][1]   = ren ? dev9p.rename(root, "new", root, name) : dev9p.unlink(root, name, 0u);
        live[ren][2] = image_cache_live_count_for_test();
        clunks[ren]  = g_clunk_seen - seen;
    }
    (void)image_cache_evict_idle_for_test();
    larder_destroy(l);
    m23_end(root);

    TEST_ASSERT(same, "premise: the image's file is the name's");
    for (u32 ren = 0; ren < 2; ren++) {
        TEST_EXPECT_EQ(live[ren][0], 1, "an idle image");
        TEST_EXPECT_EQ(rc[ren][0], -(s64)T_E_ACCES, "the server refuses");
        TEST_EXPECT_EQ(live[ren][1], 1, "and it stays");
        TEST_EXPECT_EQ(rc[ren][1], 0, "the name goes");
        TEST_EXPECT_EQ(live[ren][2], 0, "and the image with it");
        TEST_EXPECT_EQ((u64)clunks[ren], 1ull, "which closes the file at the server");
    }
}

// A program that runs while its file is removed keeps the file until its last mapping goes,
// by an unmap or with the process, and no longer.
void test_dev9p_a_removed_programs_last_mapping(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    (void)image_cache_evict_idle_for_test();
    struct larder *l = &fx_client()->larder;
    static const char name[] = "wbfile";
    int  live[2][2] = { { -1, -1 }, { -1, -1 } };
    u32  clunks[2]  = { 0, 0 };
    s64  va[2]      = { 0, 0 }, rc[2] = { -1, -1 };
    const bool was = __atomic_load_n(&fx_client()->cacheable, __ATOMIC_RELAXED);
    for (u32 exits = 0; exits < 2; exits++) {
        struct Proc *p = m29_proc();
        struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
        __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
        // The process's descriptor is closed after the map: the mapping alone has the file.
        hidx_t fd = p && p->territory && o ? handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, o) : -1;
        if (fd >= 0) {
            va[exits] = sys_mmap_file_for_proc(p, (u64)fd, PAGE_SIZE, false, 0);
            (void)handle_close(p, fd);
        } else if (o) {
            spoor_clunk(o);
        }
        __atomic_store_n(&fx_client()->cacheable, was, __ATOMIC_RELAXED);
        larder_dentry_install(l, larder_gen_snapshot(l), root->qid.path, name, sizeof(name) - 1,
                              M23_PATH, /*negative=*/false);
        rc[exits] = dev9p.unlink(root, name, 0u);
        live[exits][0] = image_cache_live_count_for_test();
        u32 seen = g_clunk_seen;
        if (!exits && p && va[0] > 0) rc[0] |= burrow_detach_range(p, (u64)va[0], PAGE_SIZE);
        else m29_proc_end(p);
        live[exits][1] = image_cache_live_count_for_test();
        clunks[exits]  = g_clunk_seen - seen;
        if (!exits) m29_proc_end(p);
    }
    (void)image_cache_evict_idle_for_test();
    larder_destroy(l);
    m23_end(root);

    for (u32 exits = 0; exits < 2; exits++) {
        TEST_ASSERT(va[exits] > 0 && rc[exits] == 0, "a mapped file is removed");
        TEST_EXPECT_EQ(live[exits][0], 1, "its image is in use, and stays");
        TEST_EXPECT_EQ(live[exits][1], 0, "it goes with the last mapping");
        TEST_EXPECT_EQ((u64)clunks[exits], 1ull, "which closes the file at the server");
    }
}

// A caller that dies takes no answer, and the server may have done what it asked. The image goes.
// A dying thread leaves its closes to the session's closer. This session has none, so they are refused,
// quietly.
static struct test_dying g_m29_thread;
static struct Spoor     *g_m29_dir;
static bool              g_m29_renames;
static int               g_m29_rc;
static void m29_dying_removal(void *arg) {
    (void)arg;
    g_m29_rc = g_m29_renames ? dev9p.rename(g_m29_dir, "new", g_m29_dir, "wbfile")
                             : dev9p.unlink(g_m29_dir, "wbfile", 0u);
}
void test_dev9p_a_killed_removal_lets_the_image_go(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    (void)image_cache_evict_idle_for_test();
    struct larder *l = &fx_client()->larder;
    int  live[2][2] = { { -1, -1 }, { -1, -1 } }, rc[2] = { 0, 0 };
    const bool was = __atomic_load_n(&fx_client()->cacheable, __ATOMIC_RELAXED);
    for (u32 ren = 0; ren < 2; ren++) {
        struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
        if (!o) break;
        __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
        struct Burrow *b = image_lookup_or_create(o, 0, PAGE_SIZE, /*exec=*/true, PAGE_SIZE, NULL, false);
        __atomic_store_n(&fx_client()->cacheable, was, __ATOMIC_RELAXED);
        if (b) burrow_unref(b);
        else   spoor_clunk(o);
        live[ren][0] = image_cache_live_count_for_test();
        larder_dentry_install(l, larder_gen_snapshot(l), root->qid.path, "wbfile", sizeof("wbfile") - 1,
                              M23_PATH, /*negative=*/false);
        g_m29_dir     = root;
        g_m29_renames = ren != 0;
        g_m29_rc      = 0;
        p9_clunk_refused_quiet_for_test(true);
        bool done = false;
        if (test_dying_start(&g_m29_thread, m29_dying_removal, NULL, /*dead_now=*/true)) {
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_m29_thread));
            done = test_dying_done(&g_m29_thread);
            if (done) test_dying_reap(&g_m29_thread);
        }
        p9_clunk_refused_quiet_for_test(false);
        if (!done) break;
        rc[ren]      = g_m29_rc;
        live[ren][1] = image_cache_live_count_for_test();
    }
    if (!g_m29_thread.proc) {                   // a thread still running keeps the session
        (void)image_cache_evict_idle_for_test();
        larder_destroy(l);
        m23_end(root);
    }

    for (u32 ren = 0; ren < 2; ren++) {
        TEST_EXPECT_EQ(live[ren][0], 1, "an idle image");
        TEST_ASSERT(rc[ren] != 0, "the call is cut short");
        TEST_EXPECT_EQ(live[ren][1], 0, "the image goes, for the name may be gone");
    }
}

// A terminal or a socket has no bytes at an offset, so it backs no mapping, whatever
// size its server gives: ENODEV as Linux has it, and EPERM where code is asked for, whose
// floor stands before it. The control is the same open as a plain file: it passes all
// four, so each refusal is the type's.
void test_dev9p_a_conversation_backs_no_mapping(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    const u8 type = o ? o->qid.type : 0xff;
    struct Proc *p = m29_proc();
    hidx_t fd = -1;
    if (o && p && p->territory) {
        spoor_ref(o);
        fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, o);
        if (fd < 0) spoor_clunk(o);
    }
    const u64 at = EXEC_USER_BURROW_BASE + 0x200000ull;
    const u32 ro = (u32)VIV_PROT_READ, rw = (u32)(VIV_PROT_READ | VIV_PROT_WRITE);
    s64  r[2][4] = { { 0 } };
    bool image[2] = { false, false };
    g_tread_file_size = 100;
    for (u32 conv = 0; fd >= 0 && conv < 2; conv++) {
        if (conv) o->qid.type = QTPOLL;
        r[conv][0] = sys_mmap_file_for_proc(p, (u64)fd, PAGE_SIZE, false, 0);
        r[conv][1] = sys_mmap_fixed_file_for_proc(p, at, (u64)fd, PAGE_SIZE, ro, 0);
        r[conv][2] = sys_mmap_fixed_file_for_proc(p, at, (u64)fd, PAGE_SIZE, rw, 0);
        r[conv][3] = sys_mmap_file_for_proc(p, (u64)fd, PAGE_SIZE, true, 0);
        spoor_ref(o);
        struct Burrow *b = image_lookup_or_create(o, 0, PAGE_SIZE, /*exec=*/false,
                                                  PAGE_SIZE, NULL, false);
        image[conv] = b != NULL;
        if (b) burrow_unref(b);
        else   spoor_clunk(o);
        o->qid.type = type;
    }
    g_tread_file_size = 0;
    m29_proc_end(p);
    (void)image_cache_evict_idle_for_test();
    int oc = o ? d9_close(o) : -1;
    larder_destroy(&fx_client()->larder);
    m23_end(root);

    TEST_ASSERT(fd >= 0, "a file, and a Proc to map it in");
    TEST_EXPECT_EQ(type, QTFILE, "premise: a plain file");
    TEST_ASSERT(r[0][0] > 0, "control: a file maps");
    TEST_EXPECT_EQ(r[0][1], (s64)at, "control: at a fixed address");
    TEST_EXPECT_EQ(r[0][2], (s64)at, "control: as a private copy");
    TEST_ASSERT(r[0][3] > 0, "control: as code");
    TEST_ASSERT(image[0], "control: a file has an Image");
    TEST_EXPECT_EQ(r[1][0], -(s64)T_E_NODEV, "a conversation does not map");
    TEST_EXPECT_EQ(r[1][1], -(s64)T_E_NODEV, "nor at a fixed address");
    TEST_EXPECT_EQ(r[1][2], -(s64)T_E_NODEV, "nor is it read for a private copy");
    TEST_EXPECT_EQ(r[1][3], -(s64)T_E_PERM, "nor is it code");
    TEST_ASSERT(!image[1], "nor has it an Image, whoever asks");
    TEST_EXPECT_EQ(oc, 0, "no mapping keeps it open");
}

void test_dev9p_m29_holder_maps_privately(void) {
    (void)image_cache_evict_idle_for_test();
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    bool vf = dev9p.content_versioned(f);
    bool vo = o && dev9p.content_versioned(o);
    struct Proc *p = m29_proc();
    u64 pr0 = image_cache_private_for_test();
    u64 cr0 = image_cache_creates_for_test();
    s64 mf  = m29_map(p, f);
    u64 pr1 = image_cache_private_for_test();
    u64 cr1 = image_cache_creates_for_test();
    u64 h1  = image_cache_hits_for_test();
    s64 mo1 = m29_map(p, o);
    u64 cr2 = image_cache_creates_for_test();
    u64 h2  = image_cache_hits_for_test();
    s64 mo2 = m29_map(p, o);
    u64 h3  = image_cache_hits_for_test();
    u64 pr3 = image_cache_private_for_test();
    m29_proc_end(p);
    int ev  = image_cache_evict_idle_for_test();
    int occ = o ? d9_close(o) : -1;
    int fcc = d9_close(f);
    m23_end(root);

    TEST_ASSERT(o != NULL && p != NULL, "a peer, and a Proc to map in");
    TEST_ASSERT(!vf, "the holder's open is not versioned content");
    TEST_ASSERT(vo, "a peer's open of the same file is (control)");
    TEST_ASSERT(mf > 0, "the holder maps the file");
    TEST_EXPECT_EQ(pr1 - pr0, 1ull, "privately");
    TEST_EXPECT_EQ(cr1, cr0, "registering nothing in the cache");
    TEST_ASSERT(mo1 > 0, "a peer maps it");
    TEST_EXPECT_EQ(h2, h1, "missing the holder's Image");
    TEST_EXPECT_EQ(cr2 - cr1, 1ull, "and shares a new one (control)");
    TEST_ASSERT(mo2 > 0, "the peer maps it again");
    TEST_EXPECT_EQ(h3 - h2, 1ull, "and finds that one (control)");
    TEST_EXPECT_EQ(pr3, pr1, "the peer's mappings are not private");
    TEST_EXPECT_EQ((u64)ev, 1ull, "one shared Image to evict");
    TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the peer closes");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the holder closes");
}

// A mapping keys its Image on the version its probe fetched, not on its
// descriptor's open-time one, through the mapping call itself: a descriptor
// opened at version 0 maps the file its probe says is at 5, and a descriptor
// opened at 5 finds that Image. Keyed on each descriptor's own version, the
// second would miss.
void test_dev9p_mapping_keys_on_the_probe_version(void) {
    (void)image_cache_evict_idle_for_test();
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    struct Spoor *o1 = m23_peer(root, 0 /*OREAD*/);
    g_ga_vers = 5;
    struct t_stat st;
    int sr = o1 ? dev9p.stat_native(o1, &st) : -1;
    g_tlopen_vers = 5;
    struct Spoor *o2 = m23_peer(root, 0 /*OREAD*/);
    u32 v1 = o1 ? o1->qid.vers : 0xffffffffu;
    u32 v2 = o2 ? o2->qid.vers : 0xffffffffu;
    struct Proc *p = m29_proc();
    u64 h0 = image_cache_hits_for_test();
    s64 m1 = m29_map(p, o1);
    u64 h1 = image_cache_hits_for_test();
    s64 m2 = m29_map(p, o2);
    u64 h2 = image_cache_hits_for_test();
    m29_proc_end(p);
    (void)image_cache_evict_idle_for_test();
    g_ga_vers     = 0;
    g_tlopen_vers = 0;
    int c1 = o1 ? d9_close(o1) : -1;
    int c2 = o2 ? d9_close(o2) : -1;
    larder_destroy(&fx_client()->larder);
    m23_end(root);

    TEST_ASSERT(o1 != NULL && o2 != NULL && p != NULL, "two opens, and a Proc to map in");
    TEST_EXPECT_EQ((u64)v1, 0ull, "premise: the first was opened at version 0");
    TEST_ASSERT(sr == 0 && st.qid_vers == 5u, "premise: the probe says 5");
    TEST_EXPECT_EQ((u64)v2, 5ull, "premise: the second was opened at 5");
    TEST_ASSERT(m1 > 0 && m2 > 0, "both map");
    TEST_EXPECT_EQ(h1, h0, "the first misses the empty cache");
    TEST_EXPECT_EQ(h2 - h1, 1ull, "the second finds the Image the first keyed on its probe's version");
    TEST_ASSERT(c1 == 0 && c2 == 0, "both close");
}

// A loss of each of P9_WB_LOSS_MAX other files: the table's oldest record, the
// file's own when it is the only one, is evicted.
static void wb_evict_the_file(void) {
    for (u32 i = 0; i < P9_WB_LOSS_MAX; i++)
        dev9p_wb_test_loss(fx_client(), 0x1000u + i, -T_E_IO);
}

// A refusal that retires between a leg's look, which found the run held, and its
// flush, which finds nothing left, is the fsync's answer, as the leg's own
// refusal is (vote M25). The holder's own fsync runs inside that window here. Its
// refusal is recorded too (vote M30a), so a third open is told by the record; with
// the record evicted inside the window, the third open hears nothing and the
// peer's answer is the leg's alone. In the control, one variable away, the
// holder's fsync lands the run, and both fsyncs are 0.
static struct Spoor *g_win_holder;
static int           g_win_rc;
static bool          g_win_evict;

static void win_holder_fsync(void *arg) {
    (void)arg;
    g_win_rc = dev9p.fsync(g_win_holder, 0);
    if (g_win_evict) wb_evict_the_file();
}

static void win_leg(u32 ecode, bool evict, int *fo, int *fq, int *fh, u32 *seen) {
    *fo = 1; *fq = 1; *fh = 1; *seen = 0xffffffffu;
    u8 *chunk = m23_chunk();
    struct Spoor *root = NULL;
    struct Spoor *f = chunk ? wb_make_created(&root) : NULL;
    if (!f) return;
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    struct Spoor *q = m23_peer(root, 0 /*OREAD*/);
    wb_wire_reset();
    (void)dev9p.write(f, chunk, 256, 0);
    g_twrite_fail_ecode = ecode;
    g_win_holder = f;
    g_win_rc     = 1;
    g_win_evict  = evict;
    dev9p_wb_test_window(DEV9P_WINDOW_LEG, win_holder_fsync, NULL);
    if (o) *fo = dev9p.fsync(o, 0);
    dev9p_wb_test_window(DEV9P_WINDOW_LEG, NULL, NULL);
    g_win_evict = false;
    g_twrite_fail_ecode = 0;
    if (q) *fq = dev9p.fsync(q, 0);
    *fh   = g_win_rc;
    *seen = g_twrite_seen;
    if (o) (void)d9_close(o);
    if (q) (void)d9_close(q);
    (void)d9_close(f);
    m23_end(root);
}

void test_dev9p_m25_refusal_inside_the_leg_window(void) {
    int fo0, fq0, fh0, fo1, fq1, fh1, fo2, fq2, fh2;
    u32 s0, s1, s2;
    win_leg(28 /*ENOSPC*/, false, &fo0, &fq0, &fh0, &s0);
    win_leg(28 /*ENOSPC*/, true, &fo1, &fq1, &fh1, &s1);
    win_leg(0, false, &fo2, &fq2, &fh2, &s2);
    TEST_EXPECT_EQ((u64)(s64)fh0, (u64)(s64)-28, "the holder's fsync inside the window is refused");
    TEST_EXPECT_EQ((u64)s0, 1ull, "one Twrite: the holder's");
    TEST_EXPECT_EQ((u64)(s64)fo0, (u64)(s64)-28,
                   "the peer's fsync, whose look found the run held, returns that refusal");
    TEST_EXPECT_EQ((u64)(s64)fq0, (u64)(s64)-28, "a third open is told by the refusal's record (M30a)");
    TEST_EXPECT_EQ((u64)(s64)fh1, (u64)(s64)-28, "EVICTED: the holder's fsync inside the window is refused");
    TEST_EXPECT_EQ((u64)s1, 1ull, "EVICTED: one Twrite: the holder's");
    TEST_EXPECT_EQ((u64)(s64)fq1, 0ull, "EVICTED: the record is gone, so a third open hears nothing");
    TEST_EXPECT_EQ((u64)(s64)fo1, (u64)(s64)-28,
                   "EVICTED: the peer's fsync returns the refusal its look waited out, record or none");
    TEST_EXPECT_EQ((u64)(s64)fh2, 0ull, "CONTROL: the holder's fsync lands the run");
    TEST_EXPECT_EQ((u64)s2, 1ull, "CONTROL: one Twrite");
    TEST_EXPECT_EQ((u64)(s64)fo2, 0ull, "CONTROL: and the peer's fsync returns 0");
    TEST_EXPECT_EQ((u64)(s64)fq2, 0ull, "CONTROL: as does the third open's");
}

// Vote M25 with M30a: the refusal a peer's fsync's leg met is its answer even
// when the file's record is gone before the fsync reads it -- here a loss of each
// of P9_WB_LOSS_MAX other files evicts it between the leg and the report. A third
// open, made before, hears nothing: the record was evicted. In the control, one
// variable away, nothing evicts it, and the third open is told.
static void outlive_evict(void *arg) {
    (void)arg;
    wb_evict_the_file();
}

static void outlive_leg(bool evict, int *fo, int *fq) {
    *fo = 1; *fq = 1;
    u8 *chunk = m23_chunk();
    struct Spoor *root = NULL;
    struct Spoor *f = chunk ? wb_make_created(&root) : NULL;
    if (!f) return;
    struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
    struct Spoor *q = m23_peer(root, 0 /*OREAD*/);
    wb_wire_reset();
    (void)dev9p.write(f, chunk, 256, 0);
    g_twrite_fail_ecode = 28;   // ENOSPC
    if (evict) dev9p_wb_test_window(DEV9P_WINDOW_REPORT, outlive_evict, NULL);
    if (o) *fo = dev9p.fsync(o, 0);
    dev9p_wb_test_window(DEV9P_WINDOW_REPORT, NULL, NULL);
    g_twrite_fail_ecode = 0;
    if (q) *fq = dev9p.fsync(q, 0);
    if (o) (void)d9_close(o);
    if (q) (void)d9_close(q);
    (void)d9_close(f);
    m23_end(root);
}

void test_dev9p_m25_refusal_outlives_its_record(void) {
    int fo0, fq0, fo1, fq1;
    outlive_leg(true, &fo0, &fq0);
    outlive_leg(false, &fo1, &fq1);
    TEST_EXPECT_EQ((u64)(s64)fq0, 0ull, "the file's record was evicted between the peer's leg and its report");
    TEST_EXPECT_EQ((u64)(s64)(-fo0), 28ull, "the peer's fsync returns the refusal its leg met all the same");
    TEST_EXPECT_EQ((u64)(s64)(-fo1), 28ull, "CONTROL: nothing evicts the record: the peer's fsync returns the refusal");
    TEST_EXPECT_EQ((u64)(s64)(-fq1), 28ull, "CONTROL: and the third open is told by the record");
}

// A caught note that cancels the leg of a two-name walk ends the open with
// EINTR: the note names no component, so the resolver does not take the run one
// name at a time and walk again with the note claimed. The control, one variable
// away, has no mark: the server's EINTR is a refusal, the leg goes on, the walk
// asks again, and the open opens the file.
static void eintr_walk_leg(bool mark, int *err, u32 *wga, bool *opened) {
    *err = 0; *wga = 0xffffffffu; *opened = false;
    u8 *chunk = m23_chunk();
    struct Spoor *root = NULL;
    struct Spoor *f = chunk ? wb_make_created(&root) : NULL;
    if (!f) return;
    hidx_t base = -1;
    struct Proc *p = oc9_proc(root, &base);
    struct Handle h;
    bool hb = p && handle_get(p, base, &h) == 0;
    wb_wire_reset();
    (void)dev9p.write(f, chunk, 256, 0);
    g_wga_path_base = M23_PATH - 1u;     // "d", then "wbfile" at the holder's path
    g_wga_seen = 0;
    g_twrite_fail_ecode = P9_E_INTR;
    struct Thread *t = current_thread();
    t->note_call_unwound = mark;         // what an unwind leaves
    struct Spoor *s = hb ? stalk_err(p, (struct Spoor *)h.obj, "d/wbfile", 8, STALK_OPEN,
                                     0, err) : NULL;
    t->note_call_unwound = false;        // what the EL0-return tail clears
    g_twrite_fail_ecode = 0;
    *wga    = g_wga_seen;
    *opened = s != NULL;
    if (s) spoor_clunk(s);
    if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); }
    (void)d9_close(f);
    m23_end(root);
}

void test_dev9p_m23_stalk_eintr_names_no_component(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t != NULL && !t->note_call_unwound, "a test thread's call has no mark");
    int  e0, e1;
    u32  w0, w1;
    bool o0, o1;
    eintr_walk_leg(true, &e0, &w0, &o0);
    eintr_walk_leg(false, &e1, &w1, &o1);
    TEST_ASSERT(!o0, "a two-name open whose leg a note cancelled opens nothing");
    TEST_EXPECT_EQ((u64)e0, (u64)T_E_INTR, "and fails EINTR");
    TEST_EXPECT_EQ((u64)w0, 1ull, "after one Twalkgetattr: no step walks the run again");
    TEST_ASSERT(w1 >= 2u, "CONTROL: with no mark the leg goes on and the walk asks again");
    TEST_ASSERT(o1, "CONTROL: and the open opens the file");
}

// The stalk-level twin of m23_cached_open_interrupted_fails: the resolver ends
// the open with its cached leg's EINTR and never takes the normal path. The
// control, one variable away, has no mark: the run lands, and the open falls back
// to the normal path, which opens the file.
static void co_eintr_leg(bool mark, int *err, bool *opened, u32 *lopens) {
    *err = 0; *opened = false; *lopens = 0xffffffffu;
    u8 *chunk = m23_chunk();
    struct Spoor *root = NULL;
    struct Spoor *f = chunk ? wb_make_created(&root) : NULL;
    if (!f) return;
    g_wga_path_base = M23_PATH;
    const char *names[1] = { "wbfile" };
    size_t lens[1] = { 6 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    bool primed = m23_prime(root, names, lens, sts);
    hidx_t base = -1;
    struct Proc *p = primed ? oc9_proc(root, &base) : NULL;
    struct Handle h;
    bool hb = p && handle_get(p, base, &h) == 0;
    wb_wire_reset();
    (void)dev9p.write(f, chunk, 256, 0);
    g_lopen_seen = 0;
    if (mark) g_twrite_fail_ecode = P9_E_INTR;
    struct Thread *t = current_thread();
    t->note_call_unwound = mark;
    struct Spoor *s = hb ? stalk_err(p, (struct Spoor *)h.obj, "wbfile", 6, STALK_OPEN, 0,
                                     err) : NULL;
    t->note_call_unwound = false;
    g_twrite_fail_ecode = 0;
    *opened = s != NULL;
    *lopens = g_lopen_seen;
    if (s) spoor_clunk(s);
    if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); }
    (void)d9_close(f);
    larder_destroy(&fx_client()->larder);
    m23_end(root);
}

void test_dev9p_m23_stalk_cached_open_interrupted_fails(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t != NULL && !t->note_call_unwound, "a test thread's call has no mark");
    int  e0, e1;
    bool o0, o1;
    u32  l0, l1;
    co_eintr_leg(true, &e0, &o0, &l0);
    co_eintr_leg(false, &e1, &o1, &l1);
    TEST_ASSERT(!o0, "an open whose cached leg a note cancelled opens nothing");
    TEST_EXPECT_EQ((u64)e0, (u64)T_E_INTR, "and fails EINTR");
    TEST_EXPECT_EQ((u64)l0, 0ull, "never taking the normal path");
    TEST_ASSERT(o1, "CONTROL: with no mark the open falls back and opens the file");
    TEST_EXPECT_EQ((u64)l1, 1ull, "CONTROL: with one Tlopen");
}

// A Tsetattr the server failed may still have applied (a reply this thread never
// read), as a failed write may have landed: its attr goes, and its pages when it
// asked a size. A failed truncating Tlopen drops both too. The controls, one
// variable away: a failed mode change keeps the pages, and a failed plain open
// drops nothing.
static void drop_prime(struct larder *l) {
    struct t_stat st;
    for (size_t i = 0; i < sizeof(st); i++) ((u8 *)&st)[i] = 0;
    st.qid_path = M23_PATH;
    st.size     = 0x200;
    st.mode     = 0100644u;
    larder_attr_install(l, larder_gen_snapshot(l), M23_PATH, 0, &st, NULL);
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 5 + 2);
    larder_page_install(l, larder_gen_snapshot(l), M23_PATH, 0, 0, data, (u32)sizeof(data));
}

static void drop_look(struct larder *l, bool *attr, u32 *page) {
    struct t_stat st;
    u64 sq = 0, ps = 0;
    u8 probe[16];
    *attr = larder_attr_serve(l, M23_PATH, &st, &sq);
    *page = larder_page_serve(l, M23_PATH, 0, 0, sizeof(probe), 0, probe, &ps);
}

void test_dev9p_m24_failed_change_drops_what_it_staled(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    struct larder *l = &fx_client()->larder;
    struct Spoor *o = m23_peer(root, 2 /*ORDWR*/);
    bool a0, a1, a2, a3, ap;
    u32  p0, p1, p2, p3, pp;
    drop_prime(l);
    drop_look(l, &ap, &pp);
    g_setattr_fail_ecode = 5;
    int r0 = o ? dev9p.wstat_native(o, T_WSTAT_MODE, 0600u, 0, 0, 0, NULL) : 0;
    g_setattr_fail_ecode = 0;
    drop_look(l, &a0, &p0);
    drop_prime(l);
    g_setattr_fail_ecode = 5;
    int r1 = o ? dev9p.wstat_native(o, T_WSTAT_SIZE, 0, 0, 0, 0, NULL) : 0;
    g_setattr_fail_ecode = 0;
    drop_look(l, &a1, &p1);
    drop_prime(l);
    g_tlopen_fail_ecode = 5;
    struct Spoor *t0 = m23_peer(root, 0 /*OREAD*/);
    g_tlopen_fail_ecode = 0;
    drop_look(l, &a2, &p2);
    drop_prime(l);
    g_tlopen_fail_ecode = 5;
    struct Spoor *t1 = m23_peer(root, 1 | 0x10 /*OWRITE|OTRUNC*/);
    g_tlopen_fail_ecode = 0;
    drop_look(l, &a3, &p3);
    if (t0) (void)d9_close(t0);
    if (t1) (void)d9_close(t1);
    int occ = o ? d9_close(o) : -1;
    larder_destroy(l);
    m23_end(root);

    TEST_ASSERT(o != NULL, "an open of the file");
    TEST_ASSERT(ap && pp > 0, "premise: its attr and a page are cached");
    TEST_ASSERT(r0 != 0, "a mode change the server fails");
    TEST_ASSERT(!a0, "drops the attr: it may have applied");
    TEST_ASSERT(p0 > 0, "and keeps the pages: a mode staled none (control)");
    TEST_ASSERT(r1 != 0, "a truncate the server fails");
    TEST_ASSERT(!a1, "drops the attr");
    TEST_EXPECT_EQ((u64)p1, 0ull, "and the pages");
    TEST_ASSERT(t0 == NULL, "a plain open the server fails");
    TEST_ASSERT(a2 && p2 > 0, "drops nothing (control)");
    TEST_ASSERT(t1 == NULL, "a truncating open the server fails");
    TEST_ASSERT(!a3, "drops the attr: it may have truncated");
    TEST_EXPECT_EQ((u64)p3, 0ull, "and the pages");
    TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the open closes");
}

// A strict client never stages, so its changes run no leg and pin nothing. The
// control, one variable away: the same write on a loose client pins.
void test_dev9p_m24_strict_client_runs_no_leg(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    struct Spoor *o = m23_peer(root, 1 /*OWRITE*/);
    wb_wire_reset();
    m24_probe_on();
    long w0 = o ? dev9p.write(o, chunk, 64, 0) : -1;
    fx_client()->loose = true;
    long w1 = o ? dev9p.write(o, chunk + 64, 64, 64) : -1;
    g_m24_probe = false;
    fx_client()->loose = false;
    u32 n = g_m24_log_n;
    u8  ty0 = g_m24_type[0], ty1 = g_m24_type[1];
    u32 pn0 = g_m24_pins[0], pn1 = g_m24_pins[1];
    int occ = o ? d9_close(o) : -1;
    m23_end(root);

    TEST_ASSERT(o != NULL, "an open for writing");
    TEST_EXPECT_EQ((u64)w0, 64ull, "a strict client's write is taken");
    TEST_EXPECT_EQ((u64)w1, 64ull, "and a loose one's");
    TEST_EXPECT_EQ((u64)n, 2ull, "two Twrites");
    TEST_ASSERT(ty0 == P9_TWRITE && pn0 == 0, "the strict client's pins nothing: it runs no leg");
    TEST_ASSERT(ty1 == P9_TWRITE && pn1 == 1, "the loose client's pins (control)");
    TEST_EXPECT_EQ((u64)(s64)occ, 0ull, "the open closes");
}

// A non-append write (the Go buildid interior pwrite) flushes the staged run
// FIRST, then writes through -- two Twrites in old-bytes-first order. A wstat
// on the staging fd also flushes first and stops staging.
void test_dev9p_wb_nonappend_writethrough(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 1000; i++) chunk[i] = wb_pat(i);
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 1000, 0), 1000ull, "stage [0,1000)");
    u8 hdr[4] = { 0xde, 0xad, 0xbe, 0xef };
    TEST_EXPECT_EQ((u64)dev9p.write(f, hdr, 4, 0), 4ull, "interior pwrite");
    TEST_EXPECT_EQ((u64)g_twrite_seen, 2ull, "flush THEN the through-write");
    TEST_ASSERT(g_twrite_log_n == 2 &&
                g_twrite_off_log[0] == 0 && g_twrite_off_log[1] == 0,
                "order: the 1000-byte flush first, the 4-byte patch second");
    TEST_EXPECT_EQ((u64)g_twrite_cap_len, 4ull, "the LAST Twrite is the patch");
    // The anchor survived (both completed ops end at/below 1000): a cursor
    // append at 1000 stages again.
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 500, 1000), 500ull, "re-stage");
    TEST_EXPECT_EQ((u64)g_twrite_seen, 0ull, "…wire-free");
    // wstat flushes the new run + stops staging on this priv.
    TEST_EXPECT_EQ((u64)dev9p.wstat_native(f, T_WSTAT_MODE, 0600u, 0, 0, 0, NULL), 0ull,
                   "wstat ok");
    TEST_EXPECT_EQ((u64)g_twrite_seen, 1ull, "wstat flushed the run first");
    struct dev9p_priv *fp = dev9p_priv_of(f);
    TEST_ASSERT(fp != NULL && !fp->wb_known, "wstat stops staging (no append anchor)");
    TEST_ASSERT(fp->wb_buf == NULL && fp->wb_cap == 0, "and gives back the dead buffer");
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 100, 1500), 100ull, "post-wstat write");
    TEST_EXPECT_EQ((u64)g_twrite_seen, 1ull, "…goes straight through");
    (void)d9_close(f);
    wb_test_end(root);
}

// stat_native through the open that holds the run patches size = max(server view, its end) --
// on BOTH the larder-serve and the wire-fetch stat paths.
void test_dev9p_wb_fstat_staged_size(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 1536; i++) chunk[i] = wb_pat(i);
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 1536, 0), 1536ull, "stage 1536");
    // First stat: wire getattr (the canonical body reports size 0x200=512),
    // patched to the staged end.
    struct t_stat st;
    TEST_EXPECT_EQ((u64)dev9p.stat_native(f, &st), 0ull, "fstat (wire path)");
    TEST_EXPECT_EQ(st.size, 1536ull, "size patched to the staged end");
    // Second stat: larder-served (installed by the first), same patch.
    TEST_EXPECT_EQ((u64)dev9p.stat_native(f, &st), 0ull, "fstat (serve path)");
    TEST_EXPECT_EQ(st.size, 1536ull, "served size patched too");
    (void)d9_close(f);
    wb_test_end(root);
}

// The writer's own fstat is told the time behind its writes, and it stands still until the
// next one. SEEK_END asks for the size alone and leaves the bytes held.
void test_dev9p_wb_fstat_tells_the_time_behind_the_run(void) {
    struct Proc *p = current_thread()->proc;
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 k = 0; k < 2048; k++) chunk[k] = wb_pat(k);
    for (u32 i = 0; i < 2; i++) {
        struct Spoor *root = NULL;
        struct Spoor *f = wb_make_created(&root);
        TEST_ASSERT(f != NULL, "create");
        spoor_ref(f);
        hidx_t h = handle_alloc(p, KOBJ_SPOOR, RIGHT_WRITE, f);
        if (h < 0) spoor_clunk(f);
        wb_wire_reset();
        g_twrite_pat_on = true;
        g_ga_follows = true;
        struct t_stat one = {0}, two = {0}, end = {0};
        long w0 = dev9p.write(f, chunk, 1536, 0);
        s64  r1 = -1;
        if (i == 0) r1 = sys_fstat_for_proc(p, (u64)h, &one);
        else {
            struct exception_context ctx;
            for (int k = 0; k < 31; k++) ctx.regs[k] = 0;
            ctx.regs[8] = SYS_LSEEK;
            ctx.regs[0] = (u64)h;
            ctx.regs[2] = T_SEEK_END;
            TEST_SYSCALL_DISPATCH(&ctx);
            r1 = (s64)ctx.regs[0];
        }
        u32  sent1 = g_twrite_seen, len1 = dev9p_priv_of(f)->wb_len;
        long w1 = i ? 0 : dev9p.write(f, chunk + 1536, 512, 1536);
        u32  sent2 = g_twrite_seen, len2 = dev9p_priv_of(f)->wb_len;
        s64  r2 = sys_fstat_for_proc(p, (u64)h, &two);
        u32  sent3 = g_twrite_seen;
        int  sync = dev9p.fsync(f, 0);
        s64  r3 = sys_fstat_for_proc(p, (u64)h, &end);
        u32  sent4 = g_twrite_seen;
        if (h >= 0) handle_close(p, h);
        spoor_clunk(f);
        bool pat = g_twrite_pat_ok;
        g_ga_follows = false;
        wb_test_end(root);

        TEST_ASSERT(h >= 0, "a descriptor");
        TEST_EXPECT_EQ((u64)w0, 1536ull, "the write is held");
        TEST_EXPECT_EQ(r1, i ? 1536ll : 0ll, i ? "SEEK_END answers the length with it" : "the fstat answers");
        TEST_EXPECT_EQ((u64)sent1, i ? 0ull : 1ull, i ? "and sends nothing" : "behind the run");
        TEST_EXPECT_EQ((u64)len1, i ? 1536ull : 0ull, i ? "it is held as before" : "nothing is held");
        if (i == 0) {
            TEST_EXPECT_EQ(one.size, 1536ull, "the size has every byte");
            TEST_EXPECT_EQ(one.mtime_sec, 1ull, "and the time is the one behind them");
            TEST_EXPECT_EQ((u64)w1, 512ull, "the next write");
            TEST_EXPECT_EQ((u64)sent2, 1ull, "is held again");
            TEST_EXPECT_EQ((u64)len2, 512ull, "as a run");
        }
        TEST_EXPECT_EQ(r2, 0ll, "the next fstat answers");
        TEST_EXPECT_EQ((u64)sent3, i ? 1ull : 2ull, "behind it");
        TEST_EXPECT_EQ(two.size, i ? 1536ull : 2048ull, "with all of it");
        TEST_EXPECT_EQ((u64)(s64)sync, 0ull, "an fsync");
        TEST_EXPECT_EQ((u64)sent4, (u64)sent3, "finds nothing to send");
        TEST_EXPECT_EQ(r3, 0ll, "and an fstat behind it");
        TEST_EXPECT_EQ(end.mtime_sec, two.mtime_sec, "has the time that the one before was told");
        TEST_EXPECT_EQ(end.mtime_sec, (u64)sent3, "PREMISE: the server's clock goes with the writes");
        TEST_ASSERT(pat, "every byte as written");
    }
}

// A run that the server refuses while its writer asks for the times: the fstat answers with
// what the file has, and the writer's next write is told.
void test_dev9p_wb_fstat_leaves_a_refusal_to_the_writer(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    wb_wire_reset();
    g_ga_follows = true;
    long w0 = dev9p.write(f, chunk, 512, 0);
    g_twrite_fail_ecode = T_E_NOSPC;
    struct t_stat st = {0};
    int  sr = dev9p.stat_landed(f, &st);
    u32  left = dev9p_priv_of(f)->wb_len, unasked = g_twrite_fail_ecode;
    long w1 = dev9p.write(f, chunk, 512, 512);
    g_twrite_fail_ecode = 0;
    (void)d9_close(f);
    g_ga_follows = false;
    wb_test_end(root);

    TEST_EXPECT_EQ((u64)w0, 512ull, "the write is held");
    TEST_EXPECT_EQ((u64)unasked, 0ull, "PREMISE: the server refused the run");
    TEST_EXPECT_EQ((u64)(s64)sr, 0ull, "the fstat answers");
    TEST_EXPECT_EQ(st.size, 0ull, "with what the file has: none of the lost bytes");
    TEST_EXPECT_EQ((u64)left, 0ull, "nothing is held any more");
    TEST_EXPECT_EQ((u64)w1, (u64)(s64)-T_E_NOSPC, "the next write is told");
}

// What another thread's flush leaves when its Rwrite has come: the attr dropped, then
// the run retired. The bytes are the server's.
static void run_lands(struct dev9p_priv *p, bool forgets) {
    larder_attr_invalidate(&p->client->larder, p->wb_spoor->qid.path);
    if (!p->wb_flushers) dev9p_wb_test_flight(p->wb_spoor, DEV9P_FLIGHT_BEGINS);
    dev9p_wb_test_flight(p->wb_spoor, DEV9P_FLIGHT_LANDS);
    if (!forgets) return;
    spin_lock(&p->wb_lock);
    p->wb_known = false;
    spin_unlock(&p->wb_lock);
}

// A run that lands while its own program asks how long the file is: the answer was made
// before, so it lacks the run, and the look at the run comes too late if it comes
// behind. A program that seeks to such an end writes over its own last bytes.
void test_dev9p_wb_fstat_while_the_run_lands(void) {
    // 0: nothing lands. 1, 2: during the server's answer. 3: behind the Larder's.
    for (u32 i = 0; i < 4; i++) {
        struct Spoor *root = NULL;
        struct Spoor *f = wb_make_created(&root);
        TEST_ASSERT(f != NULL, "create");
        u8 *chunk = wb_scratch();
        TEST_ASSERT(chunk != NULL, "scratch");
        for (u32 k = 0; k < 1536; k++) chunk[k] = wb_pat(k);
        long w0 = dev9p.write(f, chunk, 1536, 0);
        struct t_stat st = {0};
        if (i == 3) {
            (void)dev9p.stat_native(f, &st);         // fills the Larder
            dev9p_wb_test_window(DEV9P_WINDOW_SERVE, m23_run_lands, dev9p_priv_of(f));
        } else if (i) {
            g_ga_lands   = dev9p_priv_of(f);
            g_ga_forgets = i == 2;
        }
        u32 ga0 = g_tgetattr_seen;
        int  sr   = dev9p.stat_native(f, &st);
        u32  ga   = g_tgetattr_seen - ga0;
        bool late = g_ga_lands != NULL || dev9p_wb_test_release_knobs() != 0;
        g_ga_lands = NULL;
        u32 left  = dev9p_priv_of(f)->wb_len;
        (void)d9_close(f);
        wb_test_end(root);

        TEST_EXPECT_EQ((u64)w0, 1536ull, "the write is held");
        TEST_EXPECT_EQ((u64)(s64)sr, 0ull, "the fstat answers");
        TEST_EXPECT_EQ((u64)ga, i == 3 ? 0ull : 1ull, "from the server, or the Larder");
        TEST_ASSERT(!late, "premise: the run landed during the ask");
        TEST_EXPECT_EQ((u64)left, i ? 0ull : 1536ull, "and is held no more (CONTROL: is held still)");
        TEST_EXPECT_EQ(st.size, 1536ull, "with every byte write() took");
    }
}

// Reaching DEV9P_WB_CAP flushes the whole run inline and staging continues;
// every payload byte that crosses the wire matches the written pattern, and
// close drains the tail. The msize-clamped flush chunks are the CF-3 short-
// write loop in action.
void test_dev9p_wb_cap_flush(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u64 budget0 = dev9p_wb_budget_used();
    u8 *big = wb_scratch();
    TEST_ASSERT(big != NULL, "scratch");
    wb_wire_reset();
    g_twrite_pat_on = true;
    // 8 x 32 KiB fill the run to exactly DEV9P_WB_CAP -- all staged.
    for (u32 c = 0; c < 8; c++) {
        u64 base = (u64)c * 32768u;
        for (u32 i = 0; i < 32768u; i++) big[i] = wb_pat(base + i);
        TEST_EXPECT_EQ((u64)dev9p.write(f, big, 32768, (s64)base), 32768ull,
                       "staged 32 KiB append");
    }
    TEST_EXPECT_EQ((u64)g_twrite_seen, 0ull, "256 KiB staged, zero wire");
    // The 9th write overflows the cap: the run flushes inline (msize-clamped
    // chunks), then the write stages into the emptied run.
    u64 base9 = 8ull * 32768u;
    for (u32 i = 0; i < 32768u; i++) big[i] = wb_pat(base9 + i);
    TEST_EXPECT_EQ((u64)dev9p.write(f, big, 32768, (s64)base9), 32768ull,
                   "9th append triggers the cap flush + stages");
    TEST_ASSERT(g_twrite_seen >= 32, "the cap flush crossed as msize chunks");
    TEST_EXPECT_EQ(g_twrite_total, 262144ull, "exactly the 256 KiB flushed");
    TEST_ASSERT(g_twrite_pat_ok, "every wire byte matches the pattern");
    u32 tw_after_cap = g_twrite_seen;
    (void)d9_close(f);   // drains the staged 9th chunk
    TEST_ASSERT(g_twrite_seen > tw_after_cap, "close drained the tail");
    TEST_EXPECT_EQ(g_twrite_total, 294912ull, "all 9 x 32 KiB on the wire");
    TEST_ASSERT(g_twrite_pat_ok, "tail bytes match too");
    TEST_EXPECT_EQ(dev9p_wb_budget_used(), budget0, "budget balanced");
    wb_test_end(root);
}

// Budget exhaustion degrades to write-through (the strict-mount behavior),
// and recovery is automatic once the budget frees: the through-write advanced
// the anchor, so the next append stages.
void test_dev9p_wb_budget_fallback(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 1000; i++) chunk[i] = wb_pat(i);
    dev9p_wb_budget_bias_for_test((s64)DEV9P_WB_BUDGET);   // exhaust
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 1000, 0), 1000ull,
                   "over-budget write still succeeds");
    TEST_EXPECT_EQ((u64)g_twrite_seen, 1ull, "…as a write-through");
    dev9p_wb_budget_bias_for_test(-(s64)DEV9P_WB_BUDGET);  // release
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 1000, 1000), 1000ull,
                   "post-release append (the through-write advanced the anchor)");
    TEST_EXPECT_EQ((u64)g_twrite_seen, 0ull, "…stages again");
    (void)d9_close(f);
    wb_test_end(root);
}

// With no budget to hold more, or no memory, an append goes through behind the run it
// continues: before it, it would leave zeros in the run's place until the run came.
static void budget_keeps_the_order_body(bool memory) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 5096; i++) chunk[i] = wb_pat(i);
    wb_wire_reset();
    g_twrite_pat_on = true;
    long w0   = dev9p.write(f, chunk, 4096, 0);      // all of the first buffer
    u32  seen = g_twrite_seen;
    u64  used = dev9p_wb_budget_used();
    if (memory) (void)dev9p_wb_fail_buffers_for_test(1);
    else        dev9p_wb_budget_bias_for_test((s64)DEV9P_WB_BUDGET);
    long w1   = dev9p.write(f, chunk + 4096, 1000, 4096);
    u32  left = memory ? dev9p_wb_fail_buffers_for_test(0) : 0;
    if (!memory) dev9p_wb_budget_bias_for_test(-(s64)DEV9P_WB_BUDGET);
    u64  used1 = dev9p_wb_budget_used();
    u32  n    = g_twrite_log_n;
    u64  o0   = g_twrite_off_log[0], ol = n ? g_twrite_off_log[n - 1] : 0;
    u64  sent = g_twrite_total;
    bool pat  = g_twrite_pat_ok;
    int  fcc  = d9_close(f);
    u64  all  = g_twrite_total;
    wb_test_end(root);

    TEST_EXPECT_EQ((u64)w0, 4096ull, "a run that fills its buffer");
    TEST_EXPECT_EQ((u64)seen, 0ull, "is held");
    TEST_EXPECT_EQ((u64)left, 0ull, "premise: the append wanted a buffer");
    TEST_EXPECT_EQ((u64)w1, 1000ull, "an append that finds no budget or no memory succeeds");
    TEST_ASSERT(used1 <= used, "and is charged nothing");
    TEST_ASSERT(n >= 2, "and more than one Twrite went out");
    TEST_EXPECT_EQ(o0, 0ull, "the run's first");
    TEST_EXPECT_EQ(ol, 4096ull, "the append's last");
    TEST_EXPECT_EQ(sent, 5096ull, "every byte once");
    TEST_ASSERT(pat, "as written");
    TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the close loses nothing");
    TEST_EXPECT_EQ(all, 5096ull, "and has nothing left to send");
}

void test_dev9p_wb_budget_keeps_the_order(void) { budget_keeps_the_order_body(false); }
void test_dev9p_wb_no_memory_keeps_the_order(void) { budget_keeps_the_order_body(true); }

// ---- G1 (term-4) write-populate: the flush installs OWN pages ----------
// The landed run's pages serve WITHOUT the cvers gate (fs_cache.tla
// EnableFlushPopulate; the loose single-writer premise). E2E revert-probe:
// pre-G1 the flush INVALIDATED the file's pages, so the post-flush read
// went to the wire (the responder answers "hello") -- both assertions fail.
void test_dev9p_wb_populate_readback(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 512; i++) chunk[i] = wb_pat(i);
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 512, 0), 512ull, "stage");
    TEST_EXPECT_EQ((u64)dev9p.fsync(f, 0), 0ull, "flush ok");
    TEST_EXPECT_EQ((u64)fx_client()->larder.page_own_installs, 1ull,
                   "one own page installed");
    // Same-priv read AFTER the flush (wb empty): the own pages serve; no wire.
    u8 rb[512];
    for (u32 i = 0; i < sizeof(rb); i++) rb[i] = 0;
    TEST_EXPECT_EQ((u64)dev9p.read(f, rb, 512, 0), 512ull, "readback length");
    TEST_EXPECT_EQ((u64)g_tread_seen, 0ull, "readback is wire-free");
    bool ok = true;
    for (u32 i = 0; i < 512; i++) if (rb[i] != wb_pat(i)) { ok = false; break; }
    TEST_ASSERT(ok, "readback bytes == the flushed run");
    // The own gate itself: a serve under an arbitrary (mismatched) cvers.
    u8 one[64];
    u32 got = larder_page_serve(&fx_client()->larder, f->qid.path, 0, 0, 64,
                                1234u, one, NULL);
    TEST_EXPECT_EQ((u64)got, 64ull, "own page serves past the cvers gate");
    // A normal (read-populate) install over the same key clears own: the
    // mismatched-cvers serve must now MISS.
    larder_page_install(&fx_client()->larder, fx_client()->larder.gen, f->qid.path,
                        0, 5u, chunk, 512);
    got = larder_page_serve(&fx_client()->larder, f->qid.path, 0, 0, 64,
                            1234u, one, NULL);
    TEST_EXPECT_EQ((u64)got, 0ull, "normal install upgrades own -> cvers gate");
    (void)d9_close(f);
    wb_test_end(root);
}

// Two flushes with an unaligned boundary: the second run's front partial
// EXTENDS the first run's own tail page (valid_len == page_off), so the whole
// [0, 8000) range serves wire-free with exact bytes.
void test_dev9p_wb_populate_append_chain(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    wb_wire_reset();
    for (u32 i = 0; i < 5000; i++) chunk[i] = wb_pat(i);
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 5000, 0), 5000ull, "stage run 1");
    TEST_EXPECT_EQ((u64)dev9p.fsync(f, 0), 0ull, "flush 1");
    for (u32 i = 0; i < 3000; i++) chunk[i] = wb_pat(5000u + i);
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 3000, 5000), 3000ull, "stage run 2");
    u64 qid = f->qid.path;
    (void)d9_close(f);                      // close = flush 2 (extends page 1)
    u8 *out = wb_scratch();
    u32 got = larder_page_serve(&fx_client()->larder, qid, 0, 0, 4096, 99u, out, NULL);
    TEST_EXPECT_EQ((u64)got, 4096ull, "page 0 full");
    bool ok = true;
    for (u32 i = 0; i < 4096; i++) if (out[i] != wb_pat(i)) { ok = false; break; }
    TEST_ASSERT(ok, "page 0 bytes");
    got = larder_page_serve(&fx_client()->larder, qid, 1, 0, 4096, 99u, out, NULL);
    TEST_EXPECT_EQ((u64)got, 3904ull, "page 1 extended to 8000-4096");
    ok = true;
    for (u32 i = 0; i < 3904; i++)
        if (out[i] != wb_pat(4096u + i)) { ok = false; break; }
    TEST_ASSERT(ok, "page 1 bytes span both runs");
    wb_test_end(root);
}

// A FAILED flush must not populate (the buggy_populate_unflushed cfg's impl
// coupling): the landed range is unknown, the file's pages drop fail-safe.
void test_dev9p_wb_populate_failed_flush(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 256; i++) chunk[i] = wb_pat(i);
    wb_wire_reset();
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 256, 0), 256ull, "stage");
    g_twrite_fail_ecode = 28;   // ENOSPC on the flush Twrite
    long fe = dev9p.fsync(f, 0);
    TEST_EXPECT_EQ((u64)(-fe), 28ull, "flush fails");
    TEST_EXPECT_EQ((u64)fx_client()->larder.page_own_installs, 0ull,
                   "no own install on the failed arm");
    u8 one[64];
    u32 got = larder_page_serve(&fx_client()->larder, f->qid.path, 0, 0, 64,
                                0u, one, NULL);
    TEST_EXPECT_EQ((u64)got, 0ull, "nothing servable after the failed flush");
    (void)d9_close(f);
    wb_test_end(root);
}


// G1b: a non-append write-through drops ONLY the pages it touched -- the
// buildid-pwrite class (a ~100-byte in-place patch on a just-flushed archive)
// must not nuke the whole file's freshly-populated own pages. Revert-probe:
// with the pre-G1b whole-file invalidate, page 1's serve below returns 0.
void test_dev9p_wb_writethrough_range_invalidate(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    wb_wire_reset();
    for (u32 i = 0; i < 8000; i++) chunk[i] = wb_pat(i);
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 8000, 0), 8000ull, "stage");
    TEST_EXPECT_EQ((u64)dev9p.fsync(f, 0), 0ull, "flush (own pages 0+1)");
    u8 one[64];
    TEST_EXPECT_EQ((u64)larder_page_serve(&fx_client()->larder, f->qid.path, 1,
                                          0, 64, 77u, one, NULL),
                   64ull, "page 1 own-serves pre-patch");
    // The buildid-shaped patch: 100 bytes at offset 100 (page 0), NON-append
    // -> flush-then-write-through -> the range invalidate touches page 0 only.
    for (u32 i = 0; i < 100; i++) chunk[i] = 0x5A;
    TEST_EXPECT_EQ((u64)dev9p.write(f, chunk, 100, 100), 100ull, "patch");
    TEST_EXPECT_EQ((u64)larder_page_serve(&fx_client()->larder, f->qid.path, 0,
                                          0, 64, 77u, one, NULL),
                   0ull, "page 0 (patched) dropped");
    u32 got = larder_page_serve(&fx_client()->larder, f->qid.path, 1, 0, 64,
                                77u, one, NULL);
    TEST_EXPECT_EQ((u64)got, 64ull, "page 1 survives the patch (range scope)");
    bool ok = true;
    for (u32 i = 0; i < 64 && ok; i++)
        if (one[i] != wb_pat(4096u + i)) ok = false;
    TEST_ASSERT(ok, "page 1 bytes intact");
    (void)d9_close(f);
    wb_test_end(root);
}

// =============================================================================
// #50: SYS_OPEN_CREATE over the dev9p LOOPBACK (VIVARIUM.md section 6.24).
// The fixture-tree battery (test_stalk.c) owns the resolution rows; these own
// the legs only dev9p's errno channel can drive: the open-NOENT -> Tlcreate
// leg, the lost-exists-race retry-open, and the OEXCL EEXIST-exact answer.
// The one-shot g_dev9p_wga_partial_n makes the open leg miss EXACTLY once, so
// the retry resolves for real; g_tlcreate_seen discriminates retry-open from
// a second create.
//
// FIXTURE LESSON (#85/#87 family, earned here): (1) every injection knob is
// cleared UNCONDITIONALLY after the call under test -- the first run of this
// battery leaked an armed Tlcreate injection into create_downgrades_parent_attr
// and broke it. (2) The loopback_send unread-reply discipline check needed the
// modeled Rclunk-drop exception: the create leg legitimately double-parks the
// parent dir fid (park the first RPC-free, p9_client_clunk_async the second),
// and the fire-and-forget Rclunk nobody reads made the single-slot loopback
// refuse the NEXT send -- killing the client (client_mark_dead_locked) for a
// pattern every real transport absorbs (the demux's #210 orphan-clunk arm).
// =============================================================================

// A Proc holding an UNOPENED fd at the loopback root (clone + clone-walk for
// its own fid -- the walkable start base). CAP_DAC_OVERRIDE: the canonical
// Rgetattr reports S_IFREG|0644/uid 0x1234, which would fail the A-2d W|X
// parent gate; the cap bypasses rwx (perm_check), and the A-2d denial row
// itself is proven in the stalk battery -- nothing is lost by bypassing here.
// The cap does not admit a create (M7): the session's ends do, so the Proc is
// stamped as its client end, as an attach over its own transport would be.
static struct Proc *oc9_proc(struct Spoor *root, hidx_t *fd_out) {
    struct Spoor *nc = spoor_clone(root);
    if (!nc) return NULL;
    struct Walkqid *w = dev9p.walk(root, nc, NULL, 0);
    if (!w) { nc->aux = NULL; spoor_unref(nc); return NULL; }
    walkqid_free(w);
    struct Proc *p = proc_alloc();
    if (!p) { spoor_clunk(nc); return NULL; }
    p->principal_id = 0x1234u;
    p->primary_gid  = 0x5678u;
    p->caps         = CAP_DAC_OVERRIDE;
    p9_client_set_ends(dev9p_priv_of(root)->client, p->principal_id, PRINCIPAL_INVALID);
    hidx_t fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, nc);
    if (fd < 0) { spoor_clunk(nc); p->state = PROC_STATE_ZOMBIE; proc_free(p); return NULL; }
    *fd_out = fd;
    return p;
}

void test_dev9p_stalk_open_errno(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    hidx_t base = -1;
    struct Proc *p = oc9_proc(root, &base);
    TEST_ASSERT(p != NULL, "proc");
    struct Handle h;
    TEST_ASSERT(handle_get(p, base, &h) == 0, "base handle");
    g_tlopen_fail_ecode = 12;
    int error = 0;
    struct Spoor *opened = stalk_err(p, (struct Spoor *)h.obj,
                                    "file", 4, STALK_OPEN, 0, &error);
    g_tlopen_fail_ecode = 0;
    TEST_ASSERT(opened == NULL, "resolver open refuses");
    TEST_EXPECT_EQ((u64)error, 12ull, "resolver preserves ENOMEM");
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
}

// The open-NOENT -> create leg: the leaf misses once (one-shot partial), the
// create answers Rlcreate(0x77), and the caller holds the created file.
void test_dev9p_open_create_noent_then_create(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    hidx_t base = -1;
    struct Proc *p = oc9_proc(root, &base);
    TEST_ASSERT(p != NULL, "proc + start fd");

    g_tlcreate_seen = 0;
    g_dev9p_wga_partial_n = 1;   // the open leg misses exactly once
    s64 fd = sys_open_create_kpath_for_proc(p, (u64)base, "newfile", 7,
                                            1 /*OWRITE*/, 0644);
    g_dev9p_wga_partial_n = 0;   // fixture hygiene: never leak an armed knob
    TEST_ASSERT(fd >= 0, "open-NOENT -> create succeeded");
    TEST_EXPECT_EQ((u64)g_tlcreate_seen, (u64)1, "exactly one Tlcreate");
    // #50 close F1: the Rclunk-drop exception is EXACT-COUNTED per leg, so a
    // future SYNCHRONOUS clunk that leaks its reply -- the discipline bug the
    // send guard exists for -- moves the count and fails here instead of
    // passing as the modeled async-clunk. The value is a MEASURED anchor
    // (uart-instrumented boot, 2026-08-25), not a derivation: the choreography
    // lives in the dirfid park/reuse pool, and a first-principles park-slot
    // model predicted it wrong. A change in EITHER direction means the clunk
    // choreography changed -- re-measure before re-pinning. This leg
    // (successful create; the parked dir fid is REUSED by the create): 0.
    TEST_EXPECT_EQ((u64)g_loopback.dropped_rclunks, (u64)0,
                   "async-clunk drop count (measured anchor)");
    struct Handle h;
    TEST_ASSERT(handle_get(p, (hidx_t)fd, &h) == 0 && h.kind == KOBJ_SPOOR,
                "created fd resolves to a Spoor handle");
    TEST_EXPECT_EQ((u64)((struct Spoor *)h.obj)->qid.path, (u64)0x77,
                   "the fd holds the CREATED file (Rlcreate qid)");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
}

// The lost-exists-race leg (the Plan 9 namec / Linux v9fs idiom): open misses
// (one-shot), the create loses the race (Rlerror EEXIST, one-shot), and the
// bounded loop's RETRY-OPEN serves the winner's file -- exactly ONE Tlcreate,
// so the recovery was the open, not a second create.
void test_dev9p_open_create_exists_race_retries_open(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    hidx_t base = -1;
    struct Proc *p = oc9_proc(root, &base);
    TEST_ASSERT(p != NULL, "proc + start fd");

    g_tlcreate_seen = 0;
    g_dev9p_wga_partial_n = 1;   // miss once; the RETRY open resolves
    g_tlcreate_fail_ecode = 17;  // EEXIST: the create loses the race
    s64 fd = sys_open_create_kpath_for_proc(p, (u64)base, "raced", 5,
                                            1 /*OWRITE*/, 0644);
    // Fixture hygiene: clear both knobs unconditionally BEFORE any assert.
    g_tlcreate_fail_ecode = 0;
    g_dev9p_wga_partial_n = 0;
    TEST_ASSERT(fd >= 0, "the loser converged by OPENING the winner's file");
    TEST_EXPECT_EQ((u64)g_tlcreate_seen, (u64)1,
                   "exactly one Tlcreate -- the recovery was the retry-open");
    // #50 close F1 (measured anchor, as above): the lost-race leg's failed
    // create clunks its clone-walked dir fid AND the stalked parent (same
    // qid) -- park + async-clunk -- and the retry-open's traffic drops the
    // staged Rclunk: 1.
    TEST_EXPECT_EQ((u64)g_loopback.dropped_rclunks, (u64)1,
                   "async-clunk drop count (measured anchor)");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
}

// OEXCL: ONE create, no open-first, no retry -- and the EEXIST is EXACT
// (-T_E_EXIST via the #99 errno channel), the lockfile caller's contract.
void test_dev9p_open_create_excl_eexist_exact(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    hidx_t base = -1;
    struct Proc *p = oc9_proc(root, &base);
    TEST_ASSERT(p != NULL, "proc + start fd");

    g_tlcreate_seen = 0;
    g_tlcreate_fail_ecode = 17;  // EEXIST
    s64 rc = sys_open_create_kpath_for_proc(p, (u64)base, "lockfile", 8,
                                            1 | SYS_WALK_OPEN_OEXCL, 0600);
    g_tlcreate_fail_ecode = 0;   // fixture hygiene
    TEST_EXPECT_EQ((u64)rc, (u64)(s64)-T_E_EXIST,
                   "OEXCL loser answers EXACTLY -T_E_EXIST (lockfile contract)");
    TEST_EXPECT_EQ((u64)g_tlcreate_seen, (u64)1,
                   "one create, no open-first, no retry");
    // #50 close F1 (measured anchor, as above): the OEXCL loser's failed
    // create runs the same double-clunk of the parent-qid pair as the
    // lost-race leg: 1.
    TEST_EXPECT_EQ((u64)g_loopback.dropped_rclunks, (u64)1,
                   "async-clunk drop count (measured anchor)");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
}

// =============================================================================
// The identity cape (IDENTITY-DESIGN 3.2, HAUL-DESIGN 4.7). The loopback owns
// every file as 0x1234:0x5678 -- the SERVER's ids. A caped session reports the
// attaching principal instead, keeps the server's mode (and its fail-closed
// rule), sends P9_NOGID on a create, and refuses chown/chgrp before the wire.
// Each caped leg sits beside an uncaped control one variable away.
// =============================================================================

#define CAPE_UID 0xC0DEu
#define CAPE_GID 0xCAFEu

// A create on a fresh session (the single-slot loopback holds one reply, so each
// create gets its own); returns the gid its T-message carried.
static u32 cape_create_gid(bool cape, u32 perm, u32 gid) {
    struct Spoor *root = make_open_client_and_root();
    if (!root) return 0xBAD0u;
    if (cape) p9_client_set_cape(fx_client(), CAPE_UID, CAPE_GID);
    u32 seen = 0xBAD1u;
    struct Spoor *nc = spoor_clone(root);
    if (nc) {
        struct Walkqid *w = dev9p.walk(root, nc, NULL, 0);   // clone-walk
        if (w) {
            walkqid_free(w);
            g_create_gid = 0xDEADBEEFu;
            bool dir = (perm & SYS_WALK_CREATE_DMDIR) != 0;
            if (dev9p.create(nc, "capefile", dir ? 0 : 1, perm, gid) == nc)
                seen = g_create_gid;
        }
        spoor_clunk(nc);
    }
    teardown(root);
    return seen;
}

void test_dev9p_cape(void) {
    // Uncaped control: the server's ids, and a chown reaches the wire.
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "uncaped client + root");
    struct t_stat st;
    TEST_EXPECT_EQ((u64)dev9p.stat_native(root, &st), (u64)0, "uncaped stat");
    TEST_EXPECT_EQ((u64)st.uid, (u64)0x1234u, "uncaped: the server's uid");
    TEST_EXPECT_EQ((u64)st.gid, (u64)0x5678u, "uncaped: the server's gid");
    g_setattr_valid = 0xdeadbeefu;
    TEST_EXPECT_EQ((u64)dev9p.wstat_native(root, T_WSTAT_UID, 0, 1000u, 0, 0, NULL), (u64)0,
                   "uncaped chown");
    TEST_EXPECT_EQ((u64)g_setattr_valid, (u64)T_WSTAT_UID, "uncaped: the chown reached the wire");
    teardown(root);

    // Caped, stamped before the first stat as the attach path stamps it.
    root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "caped client + root");
    p9_client_set_cape(fx_client(), CAPE_UID, CAPE_GID);
    TEST_EXPECT_EQ((u64)dev9p.stat_native(root, &st), (u64)0, "caped stat");
    TEST_EXPECT_EQ((u64)st.uid, (u64)CAPE_UID, "caped: the attacher owns it");
    TEST_EXPECT_EQ((u64)st.gid, (u64)CAPE_GID, "caped: the attacher's primary group");
    TEST_EXPECT_EQ((u64)st.mode, (u64)0100644u, "caped: the server's mode kept");
    TEST_EXPECT_EQ((u64)st.size, (u64)0x100u, "caped: the rest of the stat untouched");

    // A server that leaves the trio out: the mode stays fail-closed (0), and the
    // owner is the cape's, which never came from the server.
    g_ga_valid = 0x7ffu & ~(u64)(P9_GETATTR_MODE | P9_GETATTR_UID | P9_GETATTR_GID);
    TEST_EXPECT_EQ((u64)dev9p.stat_native(root, &st), (u64)0, "caped stat, trio omitted");
    g_ga_valid = 0x7ffu;
    TEST_EXPECT_EQ((u64)st.mode, (u64)0, "caped: an omitted mode stays fail-closed");
    TEST_EXPECT_EQ((u64)st.uid, (u64)CAPE_UID, "caped: the owner needs no server field");
    TEST_EXPECT_EQ((u64)st.gid, (u64)CAPE_GID, "caped: the group needs no server field");

    // chown / chgrp refused before the wire; chmod passes.
    g_setattr_valid = 0xdeadbeefu;
    TEST_EXPECT_EQ((u64)(s64)dev9p.wstat_native(root, T_WSTAT_UID, 0, 1000u, 0, 0, NULL),
                   (u64)(s64)-T_E_ACCES, "caped chown refused");
    TEST_EXPECT_EQ((u64)(s64)dev9p.wstat_native(root, T_WSTAT_GID, 0, 0, 2000u, 0, NULL),
                   (u64)(s64)-T_E_ACCES, "caped chgrp refused");
    TEST_EXPECT_EQ((u64)(s64)dev9p.wstat_native(root, T_WSTAT_MODE | T_WSTAT_GID, 0600u,
                                                0, 2000u, 0, NULL),
                   (u64)(s64)-T_E_ACCES, "caped chmod+chgrp refused whole");
    TEST_EXPECT_EQ((u64)g_setattr_valid, (u64)0xdeadbeefu, "no refused call reached the wire");
    TEST_EXPECT_EQ((u64)dev9p.wstat_native(root, T_WSTAT_MODE, 0640u, 0, 0, 0, NULL), (u64)0,
                   "caped chmod");
    TEST_EXPECT_EQ((u64)g_setattr_valid, (u64)T_WSTAT_MODE, "caped: the chmod reached the wire");
    TEST_EXPECT_EQ((u64)g_setattr_mode, (u64)0640u, "caped: the chmod's mode");

    // The fused walk's per-component records -- what the resolver's X-search
    // and the Larder read -- carry the cape too (the server says 0x1111:0x2222).
    {
        const char  *names[2] = { "dirA", "fileB" };
        const size_t lens[2]  = { 4, 5 };
        struct Spoor *nc = spoor_clone(root);
        TEST_ASSERT(nc != NULL, "clone");
        struct t_stat sts[2];
        struct Walkqid *w = dev9p.walk_attrs(root, nc, names, lens, 2, sts);
        TEST_ASSERT(w != NULL && w->nqid == 2, "caped walk_attrs");
        TEST_EXPECT_EQ((u64)sts[0].uid, (u64)CAPE_UID, "caped walk: element 0 owner");
        TEST_EXPECT_EQ((u64)sts[1].uid, (u64)CAPE_UID, "caped walk: element 1 owner");
        TEST_EXPECT_EQ((u64)sts[1].gid, (u64)CAPE_GID, "caped walk: element 1 group");
        TEST_EXPECT_EQ((u64)sts[1].mode, (u64)0100644u, "caped walk: the server's mode");
        walkqid_free(w);
        spoor_clunk(nc);
        (void)p9_client_reader_pump_ready(fx_client());   // drain the async Rclunk
    }
    teardown(root);

    // A create names no group to a caped server; the uncaped one sends the
    // caller's.
    TEST_EXPECT_EQ((u64)cape_create_gid(false, 0644u, 1000u), (u64)1000u,
                   "uncaped Tlcreate: the caller's gid");
    TEST_EXPECT_EQ((u64)cape_create_gid(true, 0644u, 1000u), (u64)P9_NOGID,
                   "caped Tlcreate: gid (u32)-1");
    TEST_EXPECT_EQ((u64)cape_create_gid(false, SYS_WALK_CREATE_DMDIR | 0755u, 1000u),
                   (u64)1000u, "uncaped Tmkdir: the caller's gid");
    TEST_EXPECT_EQ((u64)cape_create_gid(true, SYS_WALK_CREATE_DMDIR | 0755u, 1000u),
                   (u64)P9_NOGID, "caped Tmkdir: gid (u32)-1");
}

// The DMSRV bits are service-post bits: a path create refuses each before
// resolving anything. The bits come from SYS_WALK_CREATE_DMSRV_BITS, so a bit
// added there is covered here without an edit.
void test_dev9p_path_create_refuses_dmsrvcape(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    hidx_t base = -1;
    struct Proc *p = oc9_proc(root, &base);
    TEST_ASSERT(p != NULL, "proc + start fd");
    u32 tried = 0;
    for (u32 bit = 1; bit != 0; bit <<= 1) {
        if (!(SYS_WALK_CREATE_DMSRV_BITS & bit)) continue;
        tried |= bit;
        g_tlcreate_seen = 0;
        TEST_EXPECT_EQ((u64)sys_open_create_kpath_for_proc(p, (u64)base, "newfile", 7, 1,
                                                           bit | 0644u),
                       (u64)(s64)-T_E_INVAL, "a DMSRV bit on a path create -> -EINVAL");
        TEST_EXPECT_EQ((u64)g_tlcreate_seen, (u64)0, "nothing reached the wire");
    }
    TEST_EXPECT_EQ((u64)tried, (u64)SYS_WALK_CREATE_DMSRV_BITS, "every DMSRV bit was tried");
    TEST_ASSERT((tried & SYS_WALK_CREATE_DMSRVCAPE) && (tried & SYS_WALK_CREATE_DMSRVREMOTE),
                "the cape and the remote declaration among them");
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
}

// One fd-based create on a fresh session; *seen = the Tlcreates it sent.
static s64 wc_dmsrv_create(u32 perm, u32 *seen) {
    *seen = 0xBADu;
    struct Spoor *root = make_open_client_and_root();
    if (!root) return 0x7BAD;
    hidx_t base = -1;
    struct Proc *p = oc9_proc(root, &base);
    if (!p) { teardown(root); return 0x7BAE; }
    g_tlcreate_seen = 0;
    s64 r = sys_walk_create_kname_for_proc(p, (u64)base, "capefile", 8, 1 /*OWRITE*/, perm);
    *seen = g_tlcreate_seen;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
    return r;
}

// The DMSRV* service-post bits on a REGULAR fd create would reach a Tlcreate's
// wire perm, so spoor_create_install refuses each before any Dev create runs.
// The plain create is the control one variable away.
void test_dev9p_walk_create_refuses_dmsrv_bits(void) {
    u32 seen = 0;
    TEST_ASSERT(wc_dmsrv_create(0644u, &seen) >= 0, "plain fd create (control)");
    TEST_EXPECT_EQ((u64)seen, (u64)1, "control: the create reached the wire");
    // Derived from the mask (a new bit is covered without an edit here).
    u32 tried = 0;
    for (u32 bit = 1; bit != 0; bit <<= 1) {
        if (!(SYS_WALK_CREATE_DMSRV_BITS & bit)) continue;
        tried |= bit;
        TEST_EXPECT_EQ((u64)wc_dmsrv_create(bit | 0644u, &seen), (u64)(s64)-T_E_INVAL,
                       "a DMSRV bit on a regular fd create -> -EINVAL");
        TEST_EXPECT_EQ((u64)seen, (u64)0, "a refused fd create sent no Tlcreate");
    }
    TEST_EXPECT_EQ((u64)tried, (u64)SYS_WALK_CREATE_DMSRV_BITS, "every DMSRV bit was tried");
    TEST_ASSERT(tried & SYS_WALK_CREATE_DMSRVREMOTE, "the remote declaration among them");
}

// =============================================================================
// M7 (IDENTITY-DESIGN 9.7): a create through a 9P session is admitted only to a
// principal at one of the session's two ends. Every creator here holds
// CAP_DAC_OVERRIDE (oc9_proc), so the mode bits admit it and only M7 can
// refuse; each refusal sits beside an admitted control one variable away.
// =============================================================================

#define M7_CREATOR 0x1234u   // oc9_proc's principal
#define M7_OTHER_A 0x9999u
#define M7_OTHER_B 0x8888u

// One fd create of "m7file" on a fresh session whose ends are (client_end,
// server_end), by a Proc of `principal`, in a parent directory of `mode`.
// absent: the existence probe finds no such name. dev: the parent's Dev (NULL
// keeps dev9p). Returns the create's answer; *seen = the Tlcreates it sent.
static bool g_m7_cape, g_m7_remote;     // the session is a relay, marked so as its attach does
static s64 m7_create_in(u32 mode, u32 client_end, u32 server_end, u32 principal, caps_t caps,
                        bool absent, struct Dev *dev, u32 *seen) {
    *seen = 0xBADu;
    struct Spoor *root = make_open_client_and_root();
    if (!root) return 0x7BAD;
    hidx_t base = -1;
    struct Proc *p = oc9_proc(root, &base);
    if (!p) { teardown(root); return 0x7BAE; }
    p->principal_id = principal;
    p->caps         = caps;
    p9_client_set_ends(fx_client(), client_end, server_end);
    if (g_m7_cape)   p9_client_set_cape(fx_client(), client_end, 0);
    if (g_m7_remote) p9_client_set_remote(fx_client());
    struct Handle h;
    if (dev && handle_get(p, base, &h) == 0) {
        ((struct Spoor *)h.obj)->dev = dev;
        handle_put(&h);
    }
    g_tlcreate_seen  = 0;
    g_twalk_enoent_n = absent ? 1 : 0;
    u32 mode0 = g_ga_mode;
    g_ga_mode = mode;
    s64 r = sys_walk_create_kname_for_proc(p, (u64)base, "m7file", 6, 1 /*OWRITE*/, 0644);
    g_ga_mode = mode0;
    g_twalk_enoent_n = 0;    // fixture hygiene: an admitted create never consumes it
    *seen = g_tlcreate_seen;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
    return r;
}

static s64 m7_create_caps(u32 client_end, u32 server_end, u32 principal, caps_t caps,
                          bool absent, struct Dev *dev, u32 *seen) {
    return m7_create_in(0100644u, client_end, server_end, principal, caps, absent, dev, seen);
}

static s64 m7_create(u32 client_end, u32 server_end, u32 principal, bool absent,
                     struct Dev *dev, u32 *seen) {
    return m7_create_caps(client_end, server_end, principal, CAP_DAC_OVERRIDE, absent, dev,
                          seen);
}

// M158: an authority that overrides every mode creates where BOTH ends are the
// system's, and nowhere else: imperium's (CAP_DAC_OVERRIDE) and the host owner's.
// Each refusal is one variable away from the admitted create.
void test_dev9p_create_admits_authority_on_system(void) {
    const u32 sys = PRINCIPAL_SYSTEM;
    u32 seen = 0;
    static const caps_t yes[] = { CAP_DAC_OVERRIDE, CAP_HOSTOWNER };
    for (u32 i = 0; i < sizeof yes / sizeof yes[0]; i++) {
        TEST_ASSERT(m7_create_caps(sys, sys, M7_CREATOR, yes[i], true, NULL, &seen) >= 0,
                    i ? "the host owner creates where both ends are the system"
                      : "the DAC override creates where both ends are the system");
        TEST_EXPECT_EQ((u64)seen, 1ull, "its create reached the wire");
        static const struct { u32 client, server; const char *what; } no[] = {
            { PRINCIPAL_SYSTEM, M7_OTHER_A, "a home: only the client end is the system" },
            { M7_OTHER_A, PRINCIPAL_SYSTEM, "only the server end is the system" },
            { PRINCIPAL_SYSTEM, PRINCIPAL_INVALID, "a transport somebody brought" },
            { PRINCIPAL_INVALID, PRINCIPAL_INVALID, "a session never stamped" },
            { M7_OTHER_A, M7_OTHER_A, "both ends one other person" },
        };
        for (u32 k = 0; k < sizeof no / sizeof no[0]; k++) {
            TEST_EXPECT_EQ((u64)m7_create_caps(no[k].client, no[k].server, M7_CREATOR, yes[i],
                                               true, NULL, &seen),
                           (u64)(s64)-T_E_ACCES, no[k].what);
            TEST_EXPECT_EQ((u64)seen, 0ull, "the refused create sent no Tlcreate");
        }
        TEST_EXPECT_EQ((u64)m7_create_caps(sys, M7_OTHER_A, M7_CREATOR, yes[i], false, NULL,
                                           &seen),
                       (u64)(s64)-T_E_EXIST, "a home: a name that is there answers EEXIST");
        TEST_EXPECT_EQ((u64)seen, 0ull, "and sent no Tlcreate");
        TEST_EXPECT_EQ((u64)m7_create_caps(sys, sys, PRINCIPAL_INVALID, yes[i], true, NULL,
                                           &seen),
                       (u64)(s64)-T_E_ACCES, "nobody holds no authority");
        for (u32 k = 0; k < 2; k++) {
            g_m7_cape = k == 0;
            g_m7_remote = k == 1;
            s64 r = m7_create_caps(sys, sys, M7_CREATOR, yes[i], true, NULL, &seen);
            g_m7_cape = g_m7_remote = false;
            TEST_EXPECT_EQ((u64)r, (u64)(s64)-T_E_ACCES,
                           k ? "a server on another machine behind the system's"
                             : "a caped session of the system's");
            TEST_EXPECT_EQ((u64)seen, 0ull, "a relay was sent no Tlcreate");
        }
    }
    // The parent lets everybody write, or its mode would refuse this creator
    // before the rule is what answers; the control holds no right at all.
    const u32 open_to_all = 0100777u;
    TEST_ASSERT(m7_create_in(open_to_all, M7_CREATOR, sys, M7_CREATOR, 0, true, NULL,
                             &seen) >= 0,
                "control: the parent's mode lets one of the two ends create without a right");
    TEST_EXPECT_EQ((u64)seen, 1ull, "control: its create reached the wire");
    TEST_EXPECT_EQ((u64)m7_create_in(open_to_all, sys, sys, M7_CREATOR,
                                     (CAP_ALL | CAP_ELEVATION_ONLY) &
                                         ~(caps_t)(CAP_DAC_OVERRIDE | CAP_HOSTOWNER),
                                     true, NULL, &seen),
                   (u64)(s64)-T_E_ACCES, "every other right");
    TEST_EXPECT_EQ((u64)seen, 0ull, "every other right sent no Tlcreate");
}

void test_dev9p_create_admits_session_ends(void) {
    u32 seen = 0;
    TEST_ASSERT(m7_create(M7_CREATOR, PRINCIPAL_INVALID, M7_CREATOR, true, NULL, &seen) >= 0,
                "control: the client end creates");
    TEST_EXPECT_EQ((u64)seen, 1ull, "control: its create reached the wire");
    TEST_ASSERT(m7_create(M7_OTHER_A, M7_CREATOR, M7_CREATOR, true, NULL, &seen) >= 0,
                "the server end creates");
    TEST_EXPECT_EQ((u64)seen, 1ull, "the server end's create reached the wire");
    TEST_EXPECT_EQ((u64)m7_create(M7_OTHER_A, M7_OTHER_B, M7_CREATOR, true, NULL, &seen),
                   (u64)(s64)-T_E_ACCES, "a principal at neither end: EACCES, DAC override held");
    TEST_EXPECT_EQ((u64)seen, 0ull, "the refused create sent no Tlcreate");
    TEST_EXPECT_EQ((u64)m7_create(PRINCIPAL_INVALID, PRINCIPAL_INVALID, M7_CREATOR, true, NULL,
                                  &seen),
                   (u64)(s64)-T_E_ACCES, "a session whose ends were never recorded admits none");
    TEST_EXPECT_EQ((u64)seen, 0ull, "nothing reached the wire");
}

// #81: a create whose parent descriptor names a file answers ENOTDIR before any
// RPC, whatever the file's mode (spoor_create_install's type gate runs before
// the W|X check and the clone-walk). The base is the session root with QTDIR
// cleared, the type a descriptor naming a file carries.
static s64 notdir_create(bool file_base, u32 *seen) {
    *seen = 0xBADu;
    struct Spoor *root = make_open_client_and_root();
    if (!root) return 0x7BAD;
    hidx_t base = -1;
    struct Proc *p = oc9_proc(root, &base);
    if (!p) { teardown(root); return 0x7BAE; }
    p9_client_set_ends(fx_client(), M7_CREATOR, PRINCIPAL_INVALID);
    struct Spoor *bs = NULL;
    u8 was = 0;
    struct Handle h;
    if (handle_get(p, base, &h) == 0) {
        bs = (struct Spoor *)h.obj;
        was = bs->qid.type;
        if (file_base) bs->qid.type = (u8)(was & ~QTDIR);
        handle_put(&h);
    }
    g_tlcreate_seen  = 0;
    g_twalk_enoent_n = 1;
    s64 r = bs ? sys_walk_create_kname_for_proc(p, (u64)base, "nd81file", 8, 1 /*OWRITE*/, 0644)
               : 0x7BAF;
    g_twalk_enoent_n = 0;
    *seen = g_tlcreate_seen;
    if (bs) bs->qid.type = was;     // still held by p's table
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
    return r;
}

void test_dev9p_create_into_a_file_is_enotdir(void) {
    u32 seen = 0;
    TEST_ASSERT(notdir_create(false, &seen) >= 0, "control: the directory base creates");
    TEST_EXPECT_EQ((u64)seen, 1ull, "control: its create reached the wire");
    TEST_EXPECT_EQ((u64)notdir_create(true, &seen), (u64)(s64)-T_E_NOTDIR,
                   "a create whose parent descriptor names a file: ENOTDIR");
    TEST_EXPECT_EQ((u64)seen, 0ull, "nothing reached the wire");
}

void test_dev9p_create_refuses_invalid_principal(void) {
    u32 seen = 0;
    TEST_ASSERT(m7_create(M7_CREATOR, PRINCIPAL_INVALID, M7_CREATOR, true, NULL, &seen) >= 0,
                "control: a recorded principal at an end creates");
    TEST_EXPECT_EQ((u64)m7_create(PRINCIPAL_INVALID, PRINCIPAL_INVALID, PRINCIPAL_INVALID, true,
                                  NULL, &seen),
                   (u64)(s64)-T_E_ACCES, "PRINCIPAL_INVALID never matches an unrecorded end");
    TEST_EXPECT_EQ((u64)seen, 0ull, "nothing reached the wire");
}

void test_dev9p_create_refusal_keeps_eexist(void) {
    u32 seen = 0;
    TEST_EXPECT_EQ((u64)m7_create(M7_OTHER_A, M7_OTHER_B, M7_CREATOR, true, NULL, &seen),
                   (u64)(s64)-T_E_ACCES, "control: an absent name is refused EACCES");
    TEST_EXPECT_EQ((u64)m7_create(M7_OTHER_A, M7_OTHER_B, M7_CREATOR, false, NULL, &seen),
                   (u64)(s64)-T_E_EXIST, "an existing name answers EEXIST, the A-2d order");
    TEST_EXPECT_EQ((u64)seen, 0ull, "nothing reached the wire");
}

void test_dev9p_create_refusal_without_rwx_enforcement(void) {
    // A struct assignment this size lowers to a memcpy call, which the
    // freestanding kernel does not provide; the volatile store keeps the loop
    // from being recognised as one (seat_copy's idiom).
    struct Dev d9;
    volatile u8 *dst = (volatile u8 *)&d9;
    const u8 *src = (const u8 *)&dev9p;
    for (u64 i = 0; i < sizeof d9; i++) dst[i] = src[i];
    d9.perm_enforced = false;
    u32 seen = 0;
    TEST_ASSERT(m7_create(M7_CREATOR, PRINCIPAL_INVALID, M7_CREATOR, true, &d9, &seen) >= 0,
                "control: the client end creates through a Dev enforcing no rwx");
    TEST_EXPECT_EQ((u64)seen, 1ull, "control: its create reached the wire");
    TEST_EXPECT_EQ((u64)m7_create(M7_OTHER_A, M7_OTHER_B, M7_CREATOR, true, &d9, &seen),
                   (u64)(s64)-T_E_ACCES, "M7 refuses where the Dev enforces no rwx");
    TEST_EXPECT_EQ((u64)seen, 0ull, "nothing reached the wire");
}

// SYS_OPEN_CREATE's open-or-create reaches the same chokepoint once its open
// leg misses. Its control is test_dev9p_open_create_noent_then_create: the same
// call with the creator at the client end.
void test_dev9p_open_create_refuses_non_end(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    hidx_t base = -1;
    struct Proc *p = oc9_proc(root, &base);
    TEST_ASSERT(p != NULL, "proc + start fd");
    p9_client_set_ends(fx_client(), M7_OTHER_A, M7_OTHER_B);
    g_tlcreate_seen       = 0;
    g_dev9p_wga_partial_n = 1;   // the open leg misses
    g_twalk_enoent_n      = 1;   // and so does the existence probe
    s64 rc = sys_open_create_kpath_for_proc(p, (u64)base, "newfile", 7, 1 /*OWRITE*/, 0644);
    g_dev9p_wga_partial_n = 0;   // fixture hygiene, before any assert
    g_twalk_enoent_n      = 0;
    u32 seen = g_tlcreate_seen;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
    TEST_EXPECT_EQ((u64)rc, (u64)(s64)-T_E_ACCES, "open-or-create by a non-end: EACCES");
    TEST_EXPECT_EQ((u64)seen, 0ull, "no Tlcreate");
}

// M8 (IDENTITY-DESIGN 9.7): the mode that reaches the wire is the asked mode
// less the creator's umask, bounded by the parent's mode, through both create
// doors. The parent's mode is the fake's g_ga_mode; dev is the parent's Dev, as
// m7_create's (NULL keeps dev9p). Returns the wire mode.
static u32 m8_wire_mode(u32 parent_mode, u32 umask, u32 perm, bool via_open,
                        struct Dev *dev, s64 *rc) {
    *rc = 0x7BAD;
    struct Spoor *root = make_open_client_and_root();
    if (!root) return 0xBAD0u;
    hidx_t base = -1;
    struct Proc *p = oc9_proc(root, &base);
    if (!p) { teardown(root); return 0xBAD1u; }
    if (dev) {
        struct Handle h;
        if (handle_get(p, base, &h) != 0) {
            p->state = PROC_STATE_ZOMBIE;
            proc_free(p);
            teardown(root);
            return 0xBAD2u;
        }
        ((struct Spoor *)h.obj)->dev = dev;
        handle_put(&h);
    }
    (void)proc_umask_exchange(p, umask);
    p9_client_set_ends(fx_client(), M7_CREATOR, PRINCIPAL_INVALID);
    g_ga_mode     = parent_mode;
    g_create_mode = 0xDEADBEEFu;
    g_ga_fail_ecode = g_create_ga_fail;
    g_ga_valid      = g_create_ga_valid;
    if (via_open) {
        g_dev9p_wga_partial_n = 1;   // the open leg misses
        *rc = sys_open_create_kpath_for_proc(p, (u64)base, "m8file", 6, 1 /*OWRITE*/, perm);
        g_dev9p_wga_partial_n = 0;
    } else {
        bool dir = (perm & SYS_WALK_CREATE_DMDIR) != 0;
        *rc = sys_walk_create_kname_for_proc(p, (u64)base, "m8file", 6,
                                             dir ? 0 /*OREAD*/ : 1 /*OWRITE*/, perm);
    }
    g_ga_fail_ecode = 0;             // fixture hygiene, before any assert
    g_ga_valid = 0x7ffu;
    g_ga_mode = 0100644u;
    u32 wire = g_create_mode;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
    return wire;
}

// Each leg differs from a neighbour in one input. The first is the positive
// control: native code's own 0644 passes unchanged, M8 or not. The last is w4
// through a copy of dev9p that enforces no rwx (a byte loop, not a struct copy:
// the kernel has no memcpy), where the parent's mode bounds nothing and the
// umask alone applies.
void test_dev9p_create_mode_on_the_wire(void) {
    struct Dev d9;
    volatile u8 *dst = (volatile u8 *)&d9;
    const u8 *src = (const u8 *)&dev9p;
    for (u64 i = 0; i < sizeof d9; i++) dst[i] = src[i];
    d9.perm_enforced = false;
    s64 rc[8];
    u32 w0 = m8_wire_mode(040755u, 0022u, 0644u, false, NULL, &rc[0]);
    u32 w1 = m8_wire_mode(040755u, 0022u, 0666u, false, NULL, &rc[1]);
    u32 w2 = m8_wire_mode(040755u, 0u,    0666u, false, NULL, &rc[2]);
    u32 w3 = m8_wire_mode(040777u, 0077u, 0666u, false, NULL, &rc[3]);
    u32 w4 = m8_wire_mode(040700u, 0u,    0777u, false, NULL, &rc[4]);
    u32 w5 = m8_wire_mode(040750u, 0u,    SYS_WALK_CREATE_DMDIR | 0777u, false, NULL, &rc[5]);
    u32 w6 = m8_wire_mode(040755u, 0u,    0666u, true,  NULL, &rc[6]);
    u32 w7 = m8_wire_mode(040700u, 0u,    0777u, false, &d9,  &rc[7]);
    for (int i = 0; i < 8; i++) TEST_ASSERT(rc[i] >= 0, "every create succeeded");
    TEST_EXPECT_EQ(w0, 0644u, "0644 under 022 in 0755 -> 0644: native unchanged");
    TEST_EXPECT_EQ(w1, 0644u, "0666 under 022 in 0755 -> 0644");
    TEST_EXPECT_EQ(w2, 0644u, "0666 under 0 in 0755 -> 0644: the bound alone");
    TEST_EXPECT_EQ(w3, 0600u, "0666 under 077 in 0777 -> 0600: the umask alone");
    TEST_EXPECT_EQ(w4, 0711u, "0777 under 0 in 0700 -> 0711: a file's x passes");
    TEST_EXPECT_EQ(w5, 0750u, "dir 0777 under 0 in 0750 -> 0750 on the Tmkdir");
    TEST_EXPECT_EQ(w6, 0644u, "the open-create door bounds the same way");
    TEST_EXPECT_EQ(w7, 0777u, "w4 where rwx is not enforced -> 0777: no bound, the umask alone");
}

// F-5 (IDENTITY-DESIGN 3.5): the group that reaches the wire is the parent
// directory's, the fake's g_ga_gid. The creator's primary group is oc9_proc's
// 0x5678, which no leg's parent reports, so a create that sent the creator's
// group fails its leg. Returns the wire gid.
static u32 f5_wire_gid(u32 parent_gid, u32 perm, bool via_open, struct Dev *dev,
                       s64 *rc) {
    g_ga_gid     = parent_gid;
    g_create_gid = 0xDEADBEEFu;
    (void)m8_wire_mode(040755u, 0u, perm, via_open, dev, rc);
    g_ga_gid     = 0x5678u;          // fixture hygiene, before any assert
    return g_create_gid;
}

// Both doors, a file and a directory, and a copy of dev9p that enforces no rwx,
// where the stat is taken for the group alone. g1 is the control one variable
// from g0. A parent that reports no group passes none on, and one that cannot
// be stat'd refuses the create before it reaches the server.
void test_dev9p_create_group_from_parent(void) {
    struct Dev d9;
    volatile u8 *dst = (volatile u8 *)&d9;
    const u8 *src = (const u8 *)&dev9p;
    for (u64 i = 0; i < sizeof d9; i++) dst[i] = src[i];
    d9.perm_enforced = false;
    s64 rc[7];
    u32 g0 = f5_wire_gid(0x4242u, 0644u, false, NULL, &rc[0]);
    u32 g1 = f5_wire_gid(0x4343u, 0644u, false, NULL, &rc[1]);
    u32 g2 = f5_wire_gid(0x4242u, SYS_WALK_CREATE_DMDIR | 0755u, false, NULL, &rc[2]);
    u32 g3 = f5_wire_gid(0x4242u, 0644u, true, NULL, &rc[3]);
    u32 g4 = f5_wire_gid(0x4242u, 0644u, false, &d9, &rc[4]);
    g_create_ga_valid = 0x7ffu & ~(u64)P9_GETATTR_GID;
    u32 g5 = f5_wire_gid(0x4242u, 0644u, false, NULL, &rc[5]);
    g_create_ga_valid = 0x7ffu;
    g_tlcreate_seen  = 0;
    g_create_ga_fail = T_E_NOENT;
    (void)f5_wire_gid(0x4242u, 0644u, false, &d9, &rc[6]);
    g_create_ga_fail = 0;            // fixture hygiene, before any assert
    u32 created = g_tlcreate_seen;
    for (int i = 0; i < 6; i++) TEST_ASSERT(rc[i] >= 0, "the first six creates succeeded");
    TEST_EXPECT_EQ(g0, 0x4242u, "a file takes its directory's group, not the creator's");
    TEST_EXPECT_EQ(g1, 0x4343u, "another directory, another group");
    TEST_EXPECT_EQ(g2, 0x4242u, "a directory takes its parent's group on the Tmkdir");
    TEST_EXPECT_EQ(g3, 0x4242u, "the open-create door sends the same group");
    TEST_EXPECT_EQ(g4, 0x4242u, "where rwx is not enforced the stat is taken for the group");
    TEST_EXPECT_EQ(g5, GID_INVALID, "a parent that reports no group passes none on");
    TEST_EXPECT_EQ((u64)rc[6], (u64)(s64)-T_E_IO, "a parent that cannot be stat'd: EIO");
    TEST_EXPECT_EQ((u64)created, 0ull, "and no Tlcreate reached the server");
}

// p9_client_init clears the ends, so a client re-initialized in place (this
// file's fx_client(), every test) never carries its last life's. And the
// predicate's answers off a live session.
void test_dev9p_client_init_clears_ends(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client+root");
    p9_client_set_ends(fx_client(), M7_CREATOR, M7_OTHER_A);
    p9_client_set_server(fx_client(), 0x57A1u);
    bool stamped = dev9p_create_admits(root, M7_CREATOR, 0) &&
                   dev9p_create_admits(root, M7_OTHER_A, 0) &&
                   !dev9p_create_admits(root, M7_OTHER_B, 0);
    teardown(root);
    root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "the same client, re-initialized");
    u32 ce = fx_client()->client_end, se = fx_client()->server_end;
    u64 server = fx_client()->server_stripes;
    bool readmits = dev9p_create_admits(root, M7_CREATOR, 0) ||
                    dev9p_create_admits(root, M7_OTHER_A, 0);
    teardown(root);
    TEST_ASSERT(stamped, "control: a stamped session admits its two ends and no other");
    TEST_EXPECT_EQ((u64)ce, (u64)PRINCIPAL_INVALID, "re-init clears the client end");
    TEST_EXPECT_EQ((u64)se, (u64)PRINCIPAL_INVALID, "re-init clears the server end");
    TEST_EXPECT_EQ(server, 0ull, "re-init clears the serving Proc");
    TEST_ASSERT(!readmits, "so the next life admits no create");

    struct Spoor *bare = spoor_alloc(&dev9p);   // a dev9p Spoor with no priv
    struct Spoor *other = spoor_alloc(&devnone);
    TEST_ASSERT(bare != NULL && other != NULL, "two bare Spoors");
    bool bare_admits  = dev9p_create_admits(bare, M7_CREATOR, CAP_DAC_OVERRIDE);
    bool other_admits = dev9p_create_admits(other, M7_CREATOR, 0);
    spoor_unref(bare);
    spoor_unref(other);
    TEST_ASSERT(!bare_admits, "a dev9p Spoor without a priv refuses");
    TEST_ASSERT(other_admits, "another Dev's Spoor is not a 9P session");
    TEST_ASSERT(!dev9p_create_admits(NULL, M7_CREATOR, CAP_DAC_OVERRIDE), "no Spoor refuses");
}

// LR-1 (HAUL-DESIGN 4.8): the remote declaration on the mount list. A member
// entry whose source belongs to a session declared remote ends in " remote",
// and the same mount from an unmarked session does not; the covered entry of a
// union never carries it, even when the directory under the union lives in a
// remote session; an MREPL of a local tree drops it with the entry it replaced;
// and the suffix joins the whole-line rewind.
static struct Path *d9_name(const char *name) {
    struct Path *root = path_make_root();
    if (!root) return NULL;
    u64 n = 0;
    while (name[n]) n++;
    struct Path *p = path_addelem(root, name, n);
    path_unref(root);
    return p;
}

static bool d9_streq(const char *a, const char *b) {
    u64 i = 0;
    while (a[i] && b[i] && a[i] == b[i]) i++;
    return a[i] == '\0' && b[i] == '\0';
}

static struct dev9p_priv g_d9_forged;

// A byte loop: the kernel links no memset, and an aggregate zero of a struct
// this size lowers to a call to one.
static void d9_forged_zero(void) {
    u8 *b = (u8 *)&g_d9_forged;
    for (u64 i = 0; i < sizeof(g_d9_forged); i++) b[i] = 0;
}

// A mismatch prints what was rendered, so the failure names its cause.
static bool d9_ns_is(const char *got, const char *want) {
    if (d9_streq(got, want)) return true;
    uart_puts("    rendered: [");
    uart_puts(got);
    uart_puts("]\n");
    return false;
}

// Render the window of `t`'s mount list that a read of cap bytes at offset 0
// gets into buf, and NUL-terminate it; buf must hold cap + 1.
static u64 d9_ns(struct Territory *t, char *buf, u64 cap) {
    u64 n = territory_format_ns(t, 0, buf, cap);
    buf[n <= cap ? n : cap] = '\0';
    return n;
}

void test_dev9p_remote_format_ns(void) {
    char buf[160];
    struct Spoor *dn = spoor_alloc(&devnone);
    struct Spoor *mp = spoor_alloc(&devnone);
    struct Spoor *a  = spoor_alloc(&devnone);
    struct Spoor *b  = spoor_alloc(&devnone);
    TEST_ASSERT(dn && mp && a && b, "devnone Spoors");
    mp->qid.path = 0x71; mp->qid.type = QTDIR;
    a->qid.path  = 0x72;
    b->qid.path  = 0x73;
    mp->path = d9_name("m");
    TEST_ASSERT(mp->path != NULL, "name /m");
    TEST_ASSERT(!dev9p_spoor_remote(NULL), "NULL is not remote");
    TEST_ASSERT(!dev9p_spoor_remote(dn), "a Spoor of another Dev is not remote");
    struct Spoor *bare = spoor_alloc(&dev9p);
    TEST_ASSERT(bare != NULL, "a dev9p Spoor with no priv");
    TEST_ASSERT(!dev9p_spoor_remote(bare), "a dev9p Spoor with no priv is not remote");

    // Control: the same mount from an unmarked session. A session root is
    // born named "/" (dev9p_attach_client), and the source column renders
    // that name.
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client + root");
    TEST_ASSERT(!dev9p_spoor_remote(root), "a fresh session is not remote");
    struct Territory *t = territory_alloc();
    TEST_ASSERT(t != NULL, "territory");
    TEST_EXPECT_EQ(mount(t, root, mp, 0), 0, "mount the unmarked root at /m");
    d9_ns(t, buf, sizeof(buf) - 1);
    TEST_ASSERT(d9_ns_is(buf, "mount /m /\nbinds: 0\n"), "an unmarked session: no suffix");
    territory_unref(t);
    teardown(root);

    root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client + root (marked)");
    p9_client_set_remote(fx_client());
    TEST_ASSERT(dev9p_spoor_remote(root), "the marked session's root is remote");
    // A priv is read only under dev9p's magic, even one naming a remote
    // session; the same priv with the magic is the control.
    g_d9_forged.client = fx_client();
    g_d9_forged.magic  = DEV9P_PRIV_MAGIC ^ 1u;
    bare->aux = &g_d9_forged;
    TEST_ASSERT(!dev9p_spoor_remote(bare), "a priv without dev9p's magic is not read");
    g_d9_forged.magic  = DEV9P_PRIV_MAGIC;
    TEST_ASSERT(dev9p_spoor_remote(bare), "control: the same priv with the magic reads remote");
    bare->aux = NULL;
    spoor_unref(bare);
    t = territory_alloc();
    TEST_ASSERT(t != NULL, "territory 2");
    TEST_EXPECT_EQ(mount(t, root, mp, 0), 0, "mount the marked root at /m");
    d9_ns(t, buf, sizeof(buf) - 1);
    TEST_ASSERT(d9_ns_is(buf, "mount /m / remote\nbinds: 0\n"),
                "a member from a remote session ends in \" remote\"");

    // The suffix belongs to its line (#66b): a window that ends inside the next
    // line ends at this one's newline, suffix and all, and a window shorter than
    // the line holds its first bytes -- never a line closed before its suffix.
    TEST_EXPECT_EQ((int)d9_ns(t, buf, 13), 13, "a window inside \" remote\": its 13 bytes");
    TEST_ASSERT(d9_ns_is(buf, "mount /m / re"), "the line's first 13 bytes, no newline");
    TEST_EXPECT_EQ((int)d9_ns(t, buf, 17), 17, "a window short of the newline: its 17 bytes");
    TEST_ASSERT(d9_ns_is(buf, "mount /m / remote"), "the suffix whole, no newline");
    TEST_EXPECT_EQ((int)d9_ns(t, buf, 18), 18, "the whole line");
    TEST_EXPECT_EQ((int)d9_ns(t, buf, 20), 18, "a window inside the binds line ends at the line");
    TEST_ASSERT(d9_ns_is(buf, "mount /m / remote\n"), "the window is the whole line, suffix included");

    TEST_EXPECT_EQ(mount(t, b, mp, MREPL), 0, "MREPL a local tree over the remote one");
    d9_ns(t, buf, sizeof(buf) - 1);
    TEST_ASSERT(d9_ns_is(buf, "mount /m #-\nbinds: 0\n"), "nothing remote is left at /m");
    territory_unref(t);

    // A union at a directory of the remote session: its covered entry's source
    // IS a remote Spoor (asserted, so the missing suffix is the rule's doing,
    // not the fixture's), and the entry still says only " covered".
    if (root->path) path_unref(root->path);
    root->path = d9_name("h");
    TEST_ASSERT(root->path != NULL, "name /h");
    t = territory_alloc();
    TEST_ASSERT(t != NULL, "territory 3");
    TEST_EXPECT_EQ(mount(t, a, root, MBEFORE), 0, "a union at the remote directory -> [a, covered]");
    u32 f = 0;
    struct Spoor *cov = mount_member_at(t, root, 1, &f);
    TEST_ASSERT(cov == root && f == MCOVERED, "the covered entry names the remote directory");
    TEST_ASSERT(dev9p_spoor_remote(cov), "premise: the covered entry's source is remote");
    if (cov) spoor_clunk(cov);
    d9_ns(t, buf, sizeof(buf) - 1);
    TEST_ASSERT(d9_ns_is(buf, "mount /h #-\nmount /h /h covered\nbinds: 0\n"),
                "the covered entry never carries \" remote\"");
    territory_unref(t);
    teardown(root);

    spoor_unref(dn); spoor_unref(mp); spoor_unref(a); spoor_unref(b);
}

// Operator vote 2026-09-28 (ARCH 9.6.9): on the mount list a session ROOT is
// named by the file its session came over -- the name dev9p_stamp_origin took
// from the attach's transport, else that file's device spec. An unstamped root
// keeps its own "/"; a walk of a stamped root carries nothing; a stamp takes
// one root, once, and nothing else; the covered entry keeps its own name; the
// name joins the whole-line rewind; the root's close releases it.
static struct Path *d9_name2(const char *a, const char *b) {
    struct Path *first = d9_name(a);
    if (!first) return NULL;
    u64 n = 0;
    while (b[n]) n++;
    struct Path *p = path_addelem(first, b, n);
    path_unref(first);
    return p;
}

void test_dev9p_origin_format_ns(void) {
    char buf[160];
    const struct Path *on = NULL;
    char od = 0;
    struct Spoor *mp    = spoor_alloc(&devnone);
    struct Spoor *conn  = spoor_alloc(&devnone);   // a transport with a name
    struct Spoor *other = spoor_alloc(&devnone);
    struct Spoor *anon  = spoor_alloc(&devnone);   // one without
    struct Spoor *a     = spoor_alloc(&devnone);
    TEST_ASSERT(mp && conn && other && anon && a, "devnone Spoors");
    mp->qid.path = 0x81; mp->qid.type = QTDIR;
    a->qid.path  = 0x82;
    mp->path    = d9_name("m");
    conn->path  = d9_name2("srv", "home-joey");
    other->path = d9_name("elsewhere");
    TEST_ASSERT(mp->path && conn->path && other->path, "names /m, /srv/home-joey, /elsewhere");

    TEST_ASSERT(!dev9p_spoor_origin(NULL, &on, &od), "NULL has no origin");
    TEST_ASSERT(!dev9p_spoor_origin(mp, &on, &od), "a Spoor of another Dev has no origin");
    struct Spoor *bare = spoor_alloc(&dev9p);
    TEST_ASSERT(bare != NULL, "a dev9p Spoor with no priv");
    dev9p_stamp_origin(bare, conn);
    TEST_ASSERT(!dev9p_spoor_origin(bare, &on, &od), "a dev9p Spoor with no priv takes no stamp");

    // Control: an unstamped root reads the name it is born with.
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client + root");
    TEST_ASSERT(!dev9p_spoor_origin(root, &on, &od), "a fresh root has no origin");
    struct Territory *t = territory_alloc();
    TEST_ASSERT(t != NULL, "territory");
    TEST_EXPECT_EQ(mount(t, root, mp, 0), 0, "mount the unstamped root at /m");
    d9_ns(t, buf, sizeof(buf) - 1);
    TEST_ASSERT(d9_ns_is(buf, "mount /m /\nbinds: 0\n"), "an unstamped root reads its own name");
    territory_unref(t);

    // The stamp shares the transport's name (no copy, so it cannot fail), once.
    int conn_ref = conn->path->ref;
    dev9p_stamp_origin(root, conn);
    TEST_ASSERT(dev9p_spoor_origin(root, &on, &od) && on == conn->path && od == 0,
                "the root takes the connection's own name");
    TEST_EXPECT_EQ((u64)conn->path->ref, (u64)(conn_ref + 1), "the stamp holds one ref on it");
    dev9p_stamp_origin(root, other);
    TEST_ASSERT(dev9p_spoor_origin(root, &on, &od) && on == conn->path, "a second stamp changes nothing");
    TEST_EXPECT_EQ((u64)other->path->ref, (u64)1, "the refused stamp took no ref");
    TEST_ASSERT(root->path && root->path->len == 1 && root->path->s[0] == '/',
                "the root keeps its own name /");

    t = territory_alloc();
    TEST_ASSERT(t != NULL, "territory 2");
    TEST_EXPECT_EQ(mount(t, root, mp, 0), 0, "mount the stamped root at /m");
    d9_ns(t, buf, sizeof(buf) - 1);
    TEST_ASSERT(d9_ns_is(buf, "mount /m /srv/home-joey\nbinds: 0\n"),
                "a stamped root reads the file its session came over");
    p9_client_set_remote(fx_client());
    d9_ns(t, buf, sizeof(buf) - 1);
    TEST_ASSERT(d9_ns_is(buf, "mount /m /srv/home-joey remote\nbinds: 0\n"),
                "the remote suffix follows the name");
    // "mount /m /srv/home-joey remote\n" is 31 bytes: a window inside the name
    // or short of the newline holds the line's first bytes, and one that ends
    // inside the binds line ends at this line's newline.
    TEST_EXPECT_EQ((int)d9_ns(t, buf, 16), 16, "a window inside the name: its 16 bytes");
    TEST_ASSERT(d9_ns_is(buf, "mount /m /srv/ho"), "the line's first 16 bytes");
    TEST_EXPECT_EQ((int)d9_ns(t, buf, 30), 30, "a window short of the newline: its 30 bytes");
    TEST_EXPECT_EQ((int)d9_ns(t, buf, 31), 31, "the whole line");
    TEST_EXPECT_EQ((int)d9_ns(t, buf, 35), 31, "a window inside the binds line ends at the line");
    TEST_ASSERT(d9_ns_is(buf, "mount /m /srv/home-joey remote\n"), "the window is the whole line");
    territory_unref(t);

    // A walk of the root -- the clone every resolution crosses with -- has its
    // own priv and no origin, and refuses a stamp: a bind of the tree reads the
    // name it was reached by (here the "/" the clone shares).
    struct Spoor *nc = spoor_clone(root);
    TEST_ASSERT(nc != NULL, "clone target");
    struct Walkqid *w = nc ? dev9p.walk(root, nc, NULL, 0) : NULL;
    TEST_ASSERT(w != NULL && nc->aux != root->aux, "the clone walk made its own priv");
    if (w) walkqid_free(w);
    TEST_ASSERT(!dev9p_spoor_origin(nc, &on, &od), "a walk of a stamped root carries no origin");
    dev9p_stamp_origin(nc, conn);
    TEST_ASSERT(!dev9p_spoor_origin(nc, &on, &od), "a walked priv refuses the stamp");
    TEST_EXPECT_EQ((u64)conn->path->ref, (u64)(conn_ref + 1), "and took no ref");
    t = territory_alloc();
    TEST_ASSERT(t != NULL, "territory 3");
    TEST_EXPECT_EQ(mount(t, nc, mp, 0), 0, "mount the walked clone at /m");
    d9_ns(t, buf, sizeof(buf) - 1);
    TEST_ASSERT(d9_ns_is(buf, "mount /m / remote\nbinds: 0\n"), "the clone reads its own name");
    territory_unref(t);
    spoor_clunk(nc);

    // A union at the stamped root: the covered entry's source IS the stamped
    // root (asserted, so the name is the rule's doing), and its line still
    // names its own directory.
    if (root->path) path_unref(root->path);
    root->path = d9_name("h");
    TEST_ASSERT(root->path != NULL, "name /h");
    t = territory_alloc();
    TEST_ASSERT(t != NULL, "territory 4");
    TEST_EXPECT_EQ(mount(t, a, root, MBEFORE), 0, "a union at the stamped root -> [a, covered]");
    u32 f = 0;
    struct Spoor *cov = mount_member_at(t, root, 1, &f);
    TEST_ASSERT(cov == root && f == MCOVERED, "the covered entry names the stamped root");
    TEST_ASSERT(dev9p_spoor_origin(cov, &on, &od), "premise: the covered entry's source is stamped");
    if (cov) spoor_clunk(cov);
    d9_ns(t, buf, sizeof(buf) - 1);
    TEST_ASSERT(d9_ns_is(buf, "mount /h #-\nmount /h /h covered\nbinds: 0\n"),
                "the covered entry keeps its own name");
    territory_unref(t);
    teardown(root);
    TEST_EXPECT_EQ((u64)conn->path->ref, (u64)conn_ref, "the root's close released the name");

    // A transport with no name gives its device spec (a pipe reads #|).
    root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client + root (nameless transport)");
    dev9p_stamp_origin(root, anon);
    TEST_ASSERT(dev9p_spoor_origin(root, &on, &od) && on == NULL && od == anon->dc,
                "a nameless transport gives its device char");
    t = territory_alloc();
    TEST_ASSERT(t != NULL, "territory 5");
    TEST_EXPECT_EQ(mount(t, root, mp, 0), 0, "mount it at /m");
    d9_ns(t, buf, sizeof(buf) - 1);
    TEST_ASSERT(d9_ns_is(buf, "mount /m #-\nbinds: 0\n"), "the root reads the transport's device spec");
    territory_unref(t);
    teardown(root);

    // A transport whose name holds a space and a backslash: the origin writes
    // them as \040 and \134 (operator vote 97), as the other names do.
    struct Spoor *odd = spoor_alloc(&devnone);
    TEST_ASSERT(odd != NULL, "a transport for a name to escape");
    odd->path = d9_name2("srv", "a b\\c");
    root = make_open_client_and_root();
    TEST_ASSERT(root != NULL && odd->path != NULL, "client + root (a name to escape)");
    dev9p_stamp_origin(root, odd);
    TEST_ASSERT(dev9p_spoor_origin(root, &on, &od) && on == odd->path, "premise: the root takes that name");
    t = territory_alloc();
    TEST_ASSERT(t != NULL, "territory 6");
    TEST_EXPECT_EQ(mount(t, root, mp, 0), 0, "mount it at /m");
    d9_ns(t, buf, sizeof(buf) - 1);
    TEST_ASSERT(d9_ns_is(buf, "mount /m /srv/a\\040b\\134c\nbinds: 0\n"),
                "the origin's space and backslash are written as their escapes");
    territory_unref(t);
    teardown(root);
    spoor_unref(odd);

    // A cached-open priv owns no fid, like the root, but is not one: it refuses
    // the stamp. The same priv shaped as a root takes it (the control).
    d9_forged_zero();
    g_d9_forged.magic       = DEV9P_PRIV_MAGIC;
    g_d9_forged.client      = fx_client();
    g_d9_forged.fid         = P9_NOFID;
    g_d9_forged.cached_open = true;
    bare->aux = &g_d9_forged;
    dev9p_stamp_origin(bare, anon);
    TEST_ASSERT(!dev9p_spoor_origin(bare, &on, &od), "a cached-open priv refuses the stamp");
    g_d9_forged.fid         = 0;
    g_d9_forged.cached_open = false;
    dev9p_stamp_origin(bare, anon);
    TEST_ASSERT(dev9p_spoor_origin(bare, &on, &od) && od == anon->dc,
                "control: the same priv shaped as a root takes it");
    bare->aux = NULL;
    d9_forged_zero();
    spoor_unref(bare);

    spoor_unref(mp); spoor_unref(conn); spoor_unref(other); spoor_unref(anon); spoor_unref(a);
}

// =============================================================================
// B-3h file locks (ARCH 9.6.11): dev9p's half over the loopback -- what
// crosses the wire, how each answer maps, and the caches kept honest around a
// lock. The owner table and the call are test_filelock.c's.
// =============================================================================

// `fileA` walked and opened on the fixture's client, or NULL.
static struct Spoor *lk_open_mode(struct Spoor *root, int omode) {
    struct Spoor *nc = spoor_clone(root);
    if (!nc) return NULL;
    const char *names[1] = { "fileA" };
    struct Walkqid *w = dev9p.walk(root, nc, names, 1);
    if (!w) { nc->aux = NULL; spoor_unref(nc); return NULL; }
    walkqid_free(w);
    struct Spoor *o = dev9p.open(nc, omode);
    if (!o) { spoor_clunk(nc); return NULL; }
    return o;
}
static struct Spoor *lk_open_file(struct Spoor *root) { return lk_open_mode(root, 2 /*ORDWR*/); }
static struct Spoor *lk_open_read(struct Spoor *root) { return lk_open_mode(root, 0 /*OREAD*/); }

// A reference goes. The async Rclunk a last one left unread: the loopback holds
// one reply.
static void lk_drop(struct Spoor *c) {
    u32 pre = g_clunk_seen;
    spoor_clunk(c);
    if (g_clunk_seen != pre) (void)p9_client_reader_pump_ready(fx_client());
}

// A descriptor's close.
static void lk_close(struct Spoor *c) {
    (void)dev9p.fd_close(c, true);
    lk_drop(c);
}

// The principal the last Tlock named, read back from its decimal client_id.
static u32 lk_named(void) {
    u32 who = 0;
    for (u16 i = 0; i < g_tlock_cid_len && i < sizeof(g_tlock_client); i++)
        who = who * 10 + (u32)(g_tlock_client[i] - '0');
    return who;
}

static void lock_wire_and_status_body(struct Spoor *f) {
    struct dev9p_priv *fp = dev9p_priv_of(f);
    TEST_ASSERT(fp != NULL && fp->fid != P9_NOFID && !fp->cached_open,
                "an open, fid-backed file");
    lock_wire_reset();
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 100, 20, NULL), 0ll,
                   "SUCCESS -> 0");
    TEST_EXPECT_EQ(g_tlock_seen, 1u, "one Tlock");
    TEST_EXPECT_EQ(g_tlock_fid, fp->fid, "on the open file's own fid");
    TEST_EXPECT_EQ((u32)g_tlock_type, (u32)P9_LOCK_TYPE_WRLCK, "the type crosses unchanged");
    TEST_EXPECT_EQ(g_tlock_flags, 0u, "never the BLOCK flag: the kernel does the waiting");
    TEST_EXPECT_EQ(g_tlock_start, 100ull, "start");
    TEST_EXPECT_EQ(g_tlock_len, 20ull, "length");
    TEST_EXPECT_EQ(g_tlock_proc_id, fp->fid, "proc_id names the fid, which is the owner");
    // The take names the Proc's principal in decimal, so a limit on the server
    // can count what one identity holds.
    TEST_ASSERT(g_tlock_cid_len > 0 && g_tlock_cid_len <= 10, "a take names its identity");
    TEST_EXPECT_EQ(lk_named(), current_thread()->proc->principal_id, "the taking Proc's principal");
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_UN, 100, 20, NULL), 0ll, "its unlock");

    static const struct { u8 status; u32 type; s64 want; const char *what; } st[] = {
        { P9_LOCK_BLOCKED, SYS_FILE_LOCK_RD, -T_E_AGAIN, "BLOCKED -> EAGAIN" },
        { P9_LOCK_ERROR,   SYS_FILE_LOCK_WR, -T_E_NOLCK, "ERROR -> ENOLCK" },
        { P9_LOCK_GRACE,   SYS_FILE_LOCK_WR, -T_E_NOLCK, "GRACE -> ENOLCK" },
        { 9,               SYS_FILE_LOCK_WR, -T_E_NOLCK, "a status 9P2000.L has not -> ENOLCK" },
        { P9_LOCK_BLOCKED, SYS_FILE_LOCK_UN, -T_E_NOLCK, "an unlock answered BLOCKED -> ENOLCK, not EAGAIN" },
    };
    for (u32 i = 0; i < sizeof(st) / sizeof(st[0]); i++) {
        g_tlock_status = st[i].status;
        TEST_EXPECT_EQ((s64)dev9p.lock(f, st[i].type, 0, 0, NULL), st[i].want, st[i].what);
    }
    g_tlock_status = P9_LOCK_SUCCESS;

    // A server without locks answers ENOSYS or EOPNOTSUPP: ENOLCK. Its EBADF
    // is a verdict on its own fid, never the caller's descriptor: EIO.
    static const struct { u32 ecode; s64 want; const char *what; } le[] = {
        { T_E_NOLCK,     -T_E_NOLCK, "Rlerror ENOLCK -> ENOLCK" },
        { T_E_NOSYS,     -T_E_NOLCK, "Rlerror ENOSYS -> ENOLCK" },
        { T_E_OPNOTSUPP, -T_E_NOLCK, "Rlerror EOPNOTSUPP -> ENOLCK" },
        { T_E_BADF,      -T_E_IO,    "Rlerror EBADF -> EIO" },
        { T_E_ACCES,     -T_E_ACCES, "Rlerror EACCES crosses as itself" },
    };
    for (u32 i = 0; i < sizeof(le) / sizeof(le[0]); i++) {
        g_tlock_fail_ecode = le[i].ecode;
        TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, NULL), le[i].want, le[i].what);
    }
    g_tlock_fail_ecode = 0;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_UN, 0, 0, NULL), 0ll,
                   "control: the same unlock is granted once the server answers");
}

void test_dev9p_lock_wire_and_status(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *f = lk_open_file(root);
    if (f) {
        lock_wire_and_status_body(f);
        lock_wire_reset();
        lk_close(f);
    } else {
        test_fail("open fileA");
    }
    teardown(root);
}

// A set-lock lands the staged run first. A caught note that cancelled that flush
// cancelled the call: EINTR, no Tlock, and the run still staged with nothing
// latched, so an fsync resends it. One variable away each: the same EINTR with no
// mark is the server failing the write, which latches and drops the run, and the
// lock goes ahead; the mark with nothing staged sends no Twrite, and the lock goes
// ahead.
static void lk_cancelled_flush_leg(bool mark, bool staged, long *rc, u32 *twrites,
                                   u32 *tlocks, long *retry_rc, u32 *retry_twrites) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    *rc = 1; *twrites = 0xffffffffu; *tlocks = 0xffffffffu;
    *retry_rc = 1; *retry_twrites = 0xffffffffu;
    u8 *chunk = wb_scratch();
    if (!f || !chunk) { if (f) (void)d9_close(f); if (root) wb_test_end(root); return; }
    for (u32 i = 0; i < 256; i++) chunk[i] = wb_pat(i);
    struct Thread *t = current_thread();
    wb_wire_reset();
    lock_wire_reset();
    if (staged) (void)dev9p.write(f, chunk, 256, 0);
    g_twrite_fail_ecode = P9_E_INTR;
    t->note_call_unwound = mark;
    *rc = (long)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, NULL);
    t->note_call_unwound = false;
    g_twrite_fail_ecode = 0;
    *twrites = g_twrite_seen;
    *tlocks  = g_tlock_seen;
    *retry_rc = (long)dev9p.fsync(f, 0);
    *retry_twrites = g_twrite_seen - *twrites;
    if (*rc == 0) (void)dev9p.lock(f, SYS_FILE_LOCK_UN, 0, 0, NULL);
    lock_wire_reset();
    (void)d9_close(f);
    wb_test_end(root);
}

void test_dev9p_lock_cancelled_flush_says_eintr(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t != NULL && !t->note_call_unwound, "a test thread's call has no mark");
    long rc0, rc1, rc2, f0, f1, f2;
    u32 w0, l0, w1, l1, w2, l2, fw0, fw1, fw2;
    lk_cancelled_flush_leg(true, true, &rc0, &w0, &l0, &f0, &fw0);
    lk_cancelled_flush_leg(false, true, &rc1, &w1, &l1, &f1, &fw1);
    lk_cancelled_flush_leg(true, false, &rc2, &w2, &l2, &f2, &fw2);
    TEST_EXPECT_EQ((s64)rc0, -(s64)T_E_INTR, "a set-lock whose flush a note cancelled is EINTR");
    TEST_EXPECT_EQ(w0, 1u, "its Twrite went out and was cancelled");
    TEST_EXPECT_EQ(l0, 0u, "and no Tlock followed");
    TEST_EXPECT_EQ((s64)f0, 0ll, "the run stayed staged and nothing latched: an fsync succeeds");
    TEST_EXPECT_EQ(fw0, 1u, "and resends it");
    TEST_EXPECT_EQ((s64)rc1, 0ll, "CONTROL: the server's own EINTR is no cancellation");
    TEST_EXPECT_EQ(w1, 1u, "CONTROL: the Twrite went out");
    TEST_EXPECT_EQ(l1, 1u, "CONTROL: and the lock went ahead");
    TEST_EXPECT_EQ((s64)f1, -(s64)T_E_IO, "CONTROL: the server's EINTR latched as EIO: the fsync reports it");
    TEST_EXPECT_EQ(fw1, 0u, "CONTROL: and the run was dropped: nothing resent");
    TEST_EXPECT_EQ((s64)rc2, 0ll, "CONTROL: with nothing staged the mark alone refuses nothing");
    TEST_EXPECT_EQ(w2, 0u, "CONTROL: no Twrite");
    TEST_EXPECT_EQ(l2, 1u, "CONTROL: one Tlock");
    TEST_EXPECT_EQ((s64)f2, 0ll, "CONTROL: nothing staged: the fsync has nothing to report");
    TEST_EXPECT_EQ(fw2, 0u, "CONTROL: nor to send");
}

// A server keying owners by proc_id and client_id sees one owner on a fid: every
// request names what the fid's latest take named, whoever sends it. A last close's
// unlock has no caller to ask. The closer's is p9_closer.dying_last_close_with_holder.
void test_dev9p_lock_one_name_on_a_fid(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *f = lk_open_file(root);
    TEST_ASSERT(f != NULL, "open fileA");
    struct dev9p_priv *fp = dev9p_priv_of(f);
    u32 me = current_thread()->proc->principal_id;
    struct t_file_lock tl;

    lock_wire_reset();
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 1, &tl), 0ll, "a test");
    TEST_EXPECT_EQ((u32)g_tgetlock_cid_len, 0u, "names nobody before any take");

    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 1, NULL), 0ll, "a take");
    TEST_EXPECT_EQ(lk_named(), me, "names this Proc");

    // Another principal's take on this shared open file: nothing below asks this one.
    __atomic_store_n(&fp->lock_principal, 1000u, __ATOMIC_RELAXED);
    g_tgetlock_cid_len = 0xffff;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 1, &tl), 0ll, "its test");
    TEST_EXPECT_EQ((u32)g_tgetlock_cid_len, 4u, "names the taker");
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_UN, 0, 1, NULL), 0ll, "an unlock");
    TEST_EXPECT_EQ(lk_named(), 1000u, "names the taker, not the caller");

    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_RD, 0, 1, NULL), 0ll, "a take of this Proc's");
    TEST_EXPECT_EQ(lk_named(), me, "names this Proc");
    TEST_EXPECT_EQ(fp->lock_principal, me, "and is the fid's name from here on");

    // A take the server refused stands for nothing: the fid keeps its name.
    __atomic_store_n(&fp->lock_principal, 1000u, __ATOMIC_RELAXED);
    g_tlock_status = P9_LOCK_BLOCKED;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 1, NULL), (s64)-T_E_AGAIN, "a conflict");
    g_tlock_status = P9_LOCK_SUCCESS;
    TEST_EXPECT_EQ(fp->lock_principal, 1000u, "leaves the name alone");
    // One whose outcome nobody knows may stand, in the name it sent.
    g_tlock_fail_ecode = T_E_IO;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 1, NULL), (s64)-T_E_IO, "an unknown take");
    g_tlock_fail_ecode = 0;
    TEST_EXPECT_EQ(fp->lock_principal, me, "takes the name");

    __atomic_store_n(&fp->lock_principal, 1000u, __ATOMIC_RELAXED);
    lock_wire_reset();
    TEST_EXPECT_EQ((s64)dev9p.fd_close(f, true), 0ll, "the last close");
    TEST_EXPECT_EQ(g_tlock_seen, 1u, "sends its unlock");
    TEST_EXPECT_EQ(lk_named(), 1000u, "naming the taker");
    lk_drop(f);
    teardown(root);
}

// A caped server's ids are not ours (IDENTITY-DESIGN 3.2): the attach withheld the
// caller's number, and no lock request gives it away. The control is the leg above,
// one variable away.
void test_dev9p_lock_caped_names_nothing(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    p9_client_set_cape(fx_client(), CAPE_UID, CAPE_GID);
    struct Spoor *f = lk_open_file(root);
    TEST_ASSERT(f != NULL, "open fileA");
    struct t_file_lock tl;
    lock_wire_reset();
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 1, NULL), 0ll, "a take");
    TEST_EXPECT_EQ(g_tlock_seen, 1u, "reaches the server");
    TEST_EXPECT_EQ((u32)g_tlock_cid_len, 0u, "and names nobody");
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 1, &tl), 0ll, "a test");
    TEST_EXPECT_EQ((u32)g_tgetlock_cid_len, 0u, "names nobody");
    g_tlock_cid_len = 0xffff;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_UN, 0, 1, NULL), 0ll, "an unlock");
    TEST_EXPECT_EQ((u32)g_tlock_cid_len, 0u, "names nobody");
    lk_close(f);
    teardown(root);
}

static void lk_seed(u64 q) {
    static const u8 pg[8] = { 'L', 'A', 'S', 'T', 'H', 'O', 'L', 'D' };
    struct t_stat st;
    for (size_t i = 0; i < sizeof(st); i++) ((u8 *)&st)[i] = 0;
    st.mode = 0100644u;
    struct larder *l = &fx_client()->larder;
    larder_attr_install(l, larder_gen_snapshot(l), q, /*cvers=*/1, &st, NULL);
    larder_page_install(l, larder_gen_snapshot(l), q, 0, /*cvers=*/1, pg, 8);
}

static bool lk_attr_cached(u64 q) {
    struct t_stat st; u64 s0 = 0;
    return larder_attr_serve(&fx_client()->larder, q, &st, &s0);
}

static bool lk_page_cached(u64 q) {
    u8 b[8]; u64 s0 = 0;
    return larder_page_serve(&fx_client()->larder, q, 0, 0, 8, 1, b, &s0) == 8;
}

static void lock_grant_drops_larder_body(struct Spoor *f) {
    u64 q = f->qid.path;
    lock_wire_reset();
    lk_seed(q);
    TEST_ASSERT(lk_attr_cached(q) && lk_page_cached(q), "seeded: attr + page cached");

    g_tlock_status = P9_LOCK_BLOCKED;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, NULL), (s64)-T_E_AGAIN,
                   "a refused take");
    g_tlock_status = P9_LOCK_SUCCESS;
    TEST_ASSERT(lk_attr_cached(q) && lk_page_cached(q),
                "control: a refused take drops nothing");
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_UN, 0, 0, NULL), 0ll, "an unlock");
    TEST_ASSERT(lk_attr_cached(q) && lk_page_cached(q), "an unlock drops nothing");
    struct t_file_lock ans = { 0 };
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, &ans), 0ll, "a test");
    TEST_ASSERT(lk_attr_cached(q) && lk_page_cached(q), "a test drops nothing");

    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, NULL), 0ll, "a granted WR");
    TEST_ASSERT(!lk_attr_cached(q), "the grant drops the file's attr");
    TEST_ASSERT(!lk_page_cached(q), "the grant drops the file's pages");

    lk_seed(q);
    TEST_ASSERT(lk_attr_cached(q) && lk_page_cached(q), "re-seeded");
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_RD, 0, 0, NULL), 0ll, "a granted RD");
    TEST_ASSERT(!lk_attr_cached(q) && !lk_page_cached(q), "a read lock revalidates too");
}

void test_dev9p_lock_grant_drops_larder(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *f = lk_open_file(root);
    if (f) {
        lock_grant_drops_larder_body(f);
        lock_wire_reset();
        lk_close(f);
    } else {
        test_fail("open fileA");
    }
    larder_destroy(&fx_client()->larder);
    teardown(root);
}

static void lock_unlock_flushes_first_body(struct Spoor *f) {
    struct dev9p_priv *fp = dev9p_priv_of(f);
    TEST_ASSERT(fp != NULL && fp->wb_eligible, "a write-behind open");
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 512; i++) chunk[i] = wb_pat(i);
    wb_wire_reset();
    lock_wire_reset();

    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, NULL), 0ll, "take");
    TEST_EXPECT_EQ((s64)dev9p.write(f, chunk, 256, 0), 256ll, "stage under the lock");
    TEST_EXPECT_EQ(g_twrite_seen, 0u, "staged, not sent");
    g_twrite_pat_on = true;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_UN, 0, 0, NULL), 0ll, "unlock");
    TEST_EXPECT_EQ(g_twrite_seen, 1u, "the unlock flushed the run");
    TEST_EXPECT_EQ(g_twrite_cap_len, 256u, "all of it");
    TEST_ASSERT(g_twrite_pat_ok, "the staged bytes");
    TEST_EXPECT_EQ(g_tlock_seen, 2u, "take + unlock");
    TEST_ASSERT(g_twrite_last_seq < g_tlock_last_seq,
                "the flush Twrite precedes the unlock's Tlock");

    // Every set-lock lands the run first. A conversion gives up its write lock
    // and admits readers, who must read what it wrote.
    TEST_EXPECT_EQ((s64)dev9p.write(f, chunk + 256, 64, 256), 64ll, "stage again");
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, NULL), 0ll, "take again");
    TEST_EXPECT_EQ(g_twrite_seen, 2u, "the take flushed the run");
    TEST_ASSERT(g_twrite_last_seq < g_tlock_last_seq, "before its Tlock");
    TEST_EXPECT_EQ((s64)dev9p.write(f, chunk + 320, 64, 320), 64ll, "stage under the write lock");
    TEST_EXPECT_EQ(g_twrite_seen, 2u, "staged, not sent");
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_RD, 0, 0, NULL), 0ll, "convert to a read lock");
    TEST_EXPECT_EQ(g_twrite_seen, 3u, "the conversion flushed the run");
    TEST_ASSERT(g_twrite_last_seq < g_tlock_last_seq, "before its Tlock");

    // A test changes nothing, so it lands nothing.
    TEST_EXPECT_EQ((s64)dev9p.write(f, chunk + 384, 32, 384), 32ll, "stage under the read lock");
    struct t_file_lock tans;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, &tans), 0ll, "a test");
    TEST_EXPECT_EQ(g_twrite_seen, 3u, "flushes nothing");
    TEST_EXPECT_EQ((s64)dev9p.fsync(f, 0), 0ll, "an fsync");
    TEST_EXPECT_EQ(g_twrite_seen, 4u, "lands the run");

    // A flush that fails still releases: the lock must not outlive the
    // holder's unlock, and the error latches for the next write or fsync.
    TEST_EXPECT_EQ((s64)dev9p.write(f, chunk + 416, 64, 416), 64ll, "stage a last time");
    g_twrite_fail_ecode = 28;   // ENOSPC
    u32 tl = g_tlock_seen;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_UN, 0, 0, NULL), 0ll,
                   "the unlock is sent despite the failed flush");
    TEST_EXPECT_EQ(g_tlock_seen, tl + 1u, "one more Tlock");
    TEST_EXPECT_EQ((s64)dev9p.fsync(f, 0), -28ll, "the flush error latched");
}

void test_dev9p_lock_unlock_flushes_first(void) {
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create (loose)");
    lock_unlock_flushes_first_body(f);
    g_twrite_fail_ecode = 0;
    g_twrite_pat_on = false;
    lock_wire_reset();
    (void)d9_close(f);
    wb_test_end(root);
}

static void lock_test_answers_body(struct Spoor *f) {
    struct dev9p_priv *fp = dev9p_priv_of(f);
    TEST_ASSERT(fp != NULL, "priv");
    lock_wire_reset();
    struct t_file_lock ans;

    for (size_t i = 0; i < sizeof(ans); i++) ((u8 *)&ans)[i] = 0xEE;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 50, 10, &ans), 0ll,
                   "nothing in the way");
    TEST_EXPECT_EQ(g_tgetlock_seen, 1u, "one Tgetlock");
    TEST_EXPECT_EQ(g_tlock_seen, 0u, "and no Tlock: a test changes nothing");
    TEST_EXPECT_EQ(g_tgetlock_fid, fp->fid, "on the file's fid");
    TEST_EXPECT_EQ(g_tgetlock_proc_id, fp->fid, "proc_id names the fid");
    TEST_EXPECT_EQ((u32)g_tgetlock_type, (u32)P9_LOCK_TYPE_WRLCK, "the asked type");
    TEST_EXPECT_EQ(g_tgetlock_start, 50ull, "the asked start");
    TEST_EXPECT_EQ(g_tgetlock_len, 10ull, "the asked length");
    TEST_EXPECT_EQ((u32)ans.type, (u32)SYS_FILE_LOCK_UN, "answer: UN");
    TEST_EXPECT_EQ(ans.start, 50ull, "the asked range echoed: start");
    TEST_EXPECT_EQ(ans.len, 10ull, "the asked range echoed: len");
    TEST_EXPECT_EQ(ans.pid, -1, "pid -1: an owner here is not a process");

    g_gl_type = P9_LOCK_TYPE_WRLCK; g_gl_start = 40; g_gl_len = 30;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_RD, 50, 10, &ans), 0ll, "a conflict");
    TEST_EXPECT_EQ((u32)g_tgetlock_type, (u32)P9_LOCK_TYPE_RDLCK, "RD asked");
    TEST_EXPECT_EQ((u32)ans.type, (u32)SYS_FILE_LOCK_WR, "the conflicting lock's type");
    TEST_EXPECT_EQ(ans.start, 40ull, "its start, not the asked one");
    TEST_EXPECT_EQ(ans.len, 30ull, "its length");
    TEST_EXPECT_EQ(ans.pid, -1, "pid -1");

    g_gl_type = P9_LOCK_TYPE_RDLCK; g_gl_start = 0; g_gl_len = 0;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, &ans), 0ll, "a read conflict");
    TEST_EXPECT_EQ((u32)ans.type, (u32)SYS_FILE_LOCK_RD, "RD reported");
    TEST_EXPECT_EQ(ans.len, 0ull, "to EOF reported as 0");

    g_gl_type = 7;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, &ans), (s64)-T_E_IO,
                   "a type 9P2000.L has not -> EIO");
    g_gl_type = P9_LOCK_TYPE_UNLCK;

    g_tgetlock_fail_ecode = T_E_NOSYS;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, &ans), (s64)-T_E_NOLCK,
                   "Tgetlock Rlerror ENOSYS -> ENOLCK");
    g_tgetlock_fail_ecode = T_E_BADF;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, &ans), (s64)-T_E_IO,
                   "Tgetlock Rlerror EBADF -> EIO");
    g_tgetlock_fail_ecode = 0;
    TEST_EXPECT_EQ(g_tlock_seen, 0u, "no test ever sent a Tlock");
}

void test_dev9p_lock_test_answers(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *f = lk_open_file(root);
    if (f) {
        lock_test_answers_body(f);
        lock_wire_reset();
        lk_close(f);
    } else {
        test_fail("open fileA");
    }
    teardown(root);
}

static void lock_owner_clone_body(struct Spoor *root, struct Spoor *f) {
    struct dev9p_priv *fp = dev9p_priv_of(f);
    TEST_ASSERT(fp != NULL, "priv");
    lock_wire_reset();
    int err = 0;
    struct Spoor *o = dev9p.lock_owner(f, &err);
    TEST_ASSERT(o != NULL, "an owner minted");
    struct dev9p_priv *op = dev9p_priv_of(o);
    bool shape = op != NULL && op->fid != P9_NOFID && op->fid != fp->fid &&
                 op->fid_owned && op->fid_locks && (o->flag & COPEN) == 0 &&
                 o->qid.path == f->qid.path && op->client == fp->client;
    bool walk = g_twalk_clone_seen == 1 && g_twalk_clone_fid == fp->fid &&
                op != NULL && g_twalk_clone_newfid == op->fid;
    bool same = dev9p.lock_same_file(f, o) && dev9p.lock_same_file(o, f);
    bool other_file = dev9p.lock_same_file(root, f);
    u32 tl = g_tlock_seen;
    int lrc = dev9p.lock(o, SYS_FILE_LOCK_WR, 0, 0, NULL);
    bool on_own_fid = op != NULL && g_tlock_seen == tl + 1u && g_tlock_fid == op->fid;
    bool other_client = true;
    if (op) {
        struct p9_client *cl = op->client;
        op->client = (struct p9_client *)(void *)&g_loopback;   // compared only
        other_client = dev9p.lock_same_file(f, o);
        op->client = cl;
    }
    u32 c0 = g_clunk_seen;
    lk_close(o);
    TEST_ASSERT(shape, "its own owned fid, unopened, naming the same file, marked a lock fid");
    TEST_ASSERT(walk, "minted by one zero-name Twalk from the open fid into its fid");
    TEST_ASSERT(same, "lock_same_file: the open file and its owner, both ways");
    TEST_ASSERT(!other_file, "lock_same_file: another qid.path is another file");
    TEST_ASSERT(!other_client, "lock_same_file: another session is another file");
    TEST_EXPECT_EQ((s64)lrc, 0ll, "a lock through the owner");
    TEST_ASSERT(on_own_fid, "is sent on the owner's fid");
    TEST_EXPECT_EQ(g_clunk_seen, c0 + 1u, "its close clunks the fid (the server drops its locks)");

    // A server that refuses the clone of an open fid: no owner, ENOLCK.
    g_twalk_clone_fail_ecode = T_E_INVAL;
    err = 0;
    o = dev9p.lock_owner(f, &err);
    g_twalk_clone_fail_ecode = 0;
    if (o) lk_close(o);
    TEST_ASSERT(o == NULL, "a refused clone mints nothing");
    TEST_EXPECT_EQ((s64)err, (s64)-T_E_NOLCK, "and answers ENOLCK");
    // A file that has died says so, and a failed wire is still no lock.
    g_twalk_clone_fail_ecode = T_E_STALE;
    err = 0;
    o = dev9p.lock_owner(f, &err);
    g_twalk_clone_fail_ecode = 0;
    if (o) lk_close(o);
    TEST_ASSERT(o == NULL, "the clone of a dead file's fid mints nothing");
    TEST_EXPECT_EQ((s64)err, (s64)-T_E_STALE, "and answers ESTALE");
    g_twalk_clone_fail_ecode = T_E_IO;
    err = 0;
    o = dev9p.lock_owner(f, &err);
    g_twalk_clone_fail_ecode = 0;
    if (o) lk_close(o);
    TEST_ASSERT(o == NULL, "a clone the wire failed mints nothing");
    TEST_EXPECT_EQ((s64)err, (s64)-T_E_NOLCK, "and answers ENOLCK");
    err = 0;
    o = dev9p.lock_owner(f, &err);
    if (o) lk_close(o);
    TEST_ASSERT(o != NULL, "control: the same mint succeeds once the server admits the clone");
}

void test_dev9p_lock_owner_clone(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *f = lk_open_file(root);
    if (f) {
        lock_owner_clone_body(root, f);
        lock_wire_reset();
        lk_close(f);
    } else {
        test_fail("open fileA");
    }
    teardown(root);
}

// A lock fid holds locks until its clunk, so it must never be donated to the
// dir-fid cache: an unopened DIRECTORY fid on a cacheable session is exactly
// the shape dev9p_close parks.
static void lock_owner_never_parks_body(struct Spoor *root) {
    struct Spoor *d = spoor_clone(root);
    TEST_ASSERT(d != NULL, "clone");
    struct Walkqid *w = dev9p.walk(root, d, NULL, 0);
    if (!w) { d->aux = NULL; spoor_unref(d); test_fail("clone-walk"); return; }
    walkqid_free(w);
    bool dir_shape = (d->qid.type & QTDIR) && (d->flag & COPEN) == 0;
    u32 c0 = g_clunk_seen;
    lk_close(d);
    TEST_ASSERT(dir_shape, "an unopened directory");
    TEST_EXPECT_EQ(g_clunk_seen, c0, "control: its close parks the fid (no Tclunk)");

    d = spoor_clone(root);
    TEST_ASSERT(d != NULL, "clone 2");
    w = dev9p.walk(root, d, NULL, 0);
    if (!w) { d->aux = NULL; spoor_unref(d); test_fail("clone-walk 2"); return; }
    walkqid_free(w);
    int err = 0;
    struct Spoor *o = dev9p.lock_owner(d, &err);
    bool odir = o && (o->qid.type & QTDIR) && (o->flag & COPEN) == 0;
    c0 = g_clunk_seen;
    if (o) lk_close(o);
    u32 c1 = g_clunk_seen;
    lk_close(d);
    TEST_ASSERT(o != NULL && odir, "an owner of the same unopened-directory shape");
    TEST_EXPECT_EQ(c1, c0 + 1u, "a lock fid's close clunks it, never parks it");
}

void test_dev9p_lock_owner_never_parks(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    lock_owner_never_parks_body(root);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);
}

// Mint a loose cached open of fileA (the responder's qid.path 0x20) whose file
// has generation `gen`. No wire op: the Larder's hint serves the whole open.
static void co_loose_prime(struct Spoor *dir, const u8 *data, u32 n, u64 gen) {
    struct larder *l = &fx_client()->larder;
    g_ga_gen = gen;
    co_prime(dir, "fileA", 5);
    larder_page_install(l, larder_gen_snapshot(l), 0x20, 0, 0, data, n);
}

static struct Spoor *co_loose_mint(struct Spoor *root, const u8 *data, u32 n, u64 gen) {
    const char *names[1] = { "fileA" };
    size_t lens[1] = { 5 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    co_loose_prime(root, data, n, gen);
    fx_client()->loose = true;
    struct Spoor *co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    fx_client()->loose = false;
    return co;
}

// A loose cached open binds nothing at mint (B1) and learns its generation from
// the Larder. Its first need walks the run that minted it again, once, into the
// fid its take, test and Proc owner then address; an unlock that finds nothing
// bound holds nothing and costs no wire. Its close clunks the fids and gives
// back the budget and the run's base.
static void cached_open_loose_lock_body(struct Spoor *root) {
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 5 + 1);
    u64 budget0 = dev9p_co_budget_used();
    int ref0 = root->ref;
    struct Spoor *co = co_loose_mint(root, data, (u32)sizeof(data), 0x77);
    TEST_ASSERT(co != NULL, "a loose cached open");
    struct dev9p_priv *cp = dev9p_priv_of(co);
    TEST_ASSERT(cp != NULL && cp->cached_open && cp->fid == P9_NOFID &&
                cp->co_kfid == P9_NOFID, "with no fid");
    TEST_ASSERT(cp->co_start == root && root->ref == ref0 + 1, "holding the run's base");
    TEST_EXPECT_EQ((u64)cp->lock_ident, (u64)DEV9P_IDENT_GEN, "the Larder's generation");
    TEST_EXPECT_EQ(cp->lock_gen, 0x77ull, "the file's");
    TEST_EXPECT_EQ(dev9p_co_budget_used() - budget0, 0x207ull,
                   "the budget holds the snapshot and the names");

    lock_wire_reset();
    g_wga_seen = 0;
    g_ga_gen = 0x77;
    TEST_EXPECT_EQ((s64)dev9p.lock_ident(co), 0ll, "lock_ident");
    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_UN, 0, 0, NULL), 0ll,
                   "an unlock with nothing bound");
    TEST_EXPECT_EQ((u64)(g_wga_seen + g_tlock_seen + g_tgetattr_seen), 0ull,
                   "costs no wire");
    TEST_EXPECT_EQ((u64)cp->co_kfid, (u64)P9_NOFID, "and binds nothing");

    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_RD, 0, 0, NULL), 0ll, "a take");
    TEST_EXPECT_EQ((u64)g_wga_seen, 1ull, "walks the run again");
    TEST_ASSERT((g_wga_mask & P9_GETATTR_GEN) != 0, "asking the generation");
    TEST_EXPECT_EQ((u64)cp->co_kfid, (u64)g_wga_newfid, "and keeps the fid");
    u32 kept = cp->co_kfid;
    TEST_ASSERT(kept != P9_NOFID && cp->fid == P9_NOFID, "beside the priv's own fid");
    TEST_EXPECT_EQ((u64)g_tlock_fid, (u64)kept, "the take goes on it");

    struct t_file_lock ans = { 0 };
    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_RD, 0, 0, &ans), 0ll, "a test");
    TEST_EXPECT_EQ((u64)g_tgetlock_fid, (u64)kept, "goes on it");
    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_UN, 0, 0, NULL), 0ll, "an unlock");
    TEST_EXPECT_EQ(g_tlock_seen, 2u, "reaches the server once it is bound");
    TEST_EXPECT_EQ((u64)g_wga_seen, 1ull, "and nothing walked again");

    int err = 0;
    struct Spoor *o = dev9p.lock_owner(co, &err);
    TEST_ASSERT(o != NULL, "the Proc owner is minted");
    TEST_EXPECT_EQ((u64)g_twalk_clone_fid, (u64)kept, "as a clone of that fid");
    if (o) lk_close(o);

    TEST_EXPECT_EQ((s64)dev9p.lock_sync(co), 0ll, "ACQUIRE");
    TEST_EXPECT_EQ((u64)g_twalk_clone_fid, (u64)kept, "clones that fid");
    TEST_EXPECT_EQ((u64)cp->co_rfid, (u64)g_twalk_clone_newfid, "for a read fid");
    u32 rf = cp->co_rfid;
    u8 buf[16];
    long r = dev9p.read(co, buf, (long)sizeof(buf), 0);
    TEST_EXPECT_EQ((s64)r, 5ll, "a read then reaches the server");
    TEST_EXPECT_EQ((u64)g_tread_fid, (u64)rf, "through the read fid");

    g_clunk_seen = 0; g_clunk_fid_n = 0;
    spoor_clunk(co);
    TEST_EXPECT_EQ((u64)g_clunk_seen, 2ull, "the close clunks two fids");
    TEST_ASSERT((g_clunk_fids[0] == rf && g_clunk_fids[1] == kept) ||
                (g_clunk_fids[0] == kept && g_clunk_fids[1] == rf),
                "the read fid and the bound fid");
    TEST_EXPECT_EQ((s64)root->ref, (s64)ref0, "and lets go of the base");
    TEST_EXPECT_EQ(dev9p_co_budget_used(), budget0, "and of the budget");
    (void)p9_client_reader_pump_ready(fx_client());
}

void test_dev9p_cached_open_loose_lock(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    cached_open_loose_lock_body(root);
    lock_wire_reset();
    larder_destroy(&fx_client()->larder);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);
}

// Who a fid's slot is charged to, or NULL.
static void *fid_payer_of(u32 fid) {
    bool share;
    return p9_session_fid_payer_for_test(&fx_client()->session, fid, &share);
}

static bool fid_is_bound(u32 fid) {
    return p9_session_fid_bound(&fx_client()->session, fid);
}

// Map one page of the open file `f` through the image cache and unmap it, on a
// session that has proven its content versioned (vote 114).
static bool image_map_once(struct Spoor *f) {
    struct p9_client *cl = fx_client();
    bool was = __atomic_load_n(&cl->cacheable, __ATOMIC_RELAXED);
    __atomic_store_n(&cl->cacheable, true, __ATOMIC_RELAXED);
    int live = image_cache_live_count_for_test();
    spoor_ref(f);
    struct Burrow *b = image_lookup_or_create(f, 0, PAGE_SIZE, /*exec=*/false,
                                              BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    __atomic_store_n(&cl->cacheable, was, __ATOMIC_RELAXED);
    if (!b) { spoor_clunk(f); return false; }
    bool cached = image_cache_live_count_for_test() == live + 1;
    burrow_unref(b);
    return cached;
}

// ARCH 21.12 parts 5 and 7 (vote M110): a mapped file's fid stays charged to the
// Proc that opened it until nothing but the image cache holds the open.
void test_dev9p_image_keeps_charge_while_open(void) {
    image_cache_evict_idle_for_test();
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Thread *t = current_thread();
    void *own = t && t->proc ? proc_fid_payer(t->proc) : NULL;
    u64 devno = fx_client()->spoor_devno;

    // The map goes first, then the descriptor, then the entry.
    struct Spoor *f = lk_open_read(root);
    TEST_ASSERT(own != NULL && f != NULL, "a payer, and an open file");
    u32 fid = dev9p_priv_of(f)->fid;
    void *p_open = fid_payer_of(fid);
    bool cached = image_map_once(f);
    void *p_unmapped = fid_payer_of(fid);
    g_clunk_seen = 0;
    spoor_clunk(f);
    void *p_closed = fid_payer_of(fid);
    bool bound = fid_is_bound(fid);
    u64 clunks = g_clunk_seen;
    int n = image_cache_reclaim_dev(dev9p.dc, devno);
    u64 clunks2 = g_clunk_seen;
    bool bound2 = fid_is_bound(fid);
    (void)p9_client_reader_pump_ready(fx_client());

    // The entry goes first, while the descriptor is open.
    struct Spoor *g = lk_open_read(root);
    u32 gfid = g ? dev9p_priv_of(g)->fid : P9_NOFID;
    bool cached2 = g && image_map_once(g);
    g_clunk_seen = 0;
    int n2 = image_cache_reclaim_dev(dev9p.dc, devno);
    void *p_evicted = g ? fid_payer_of(gfid) : NULL;
    u64 clunks3 = g_clunk_seen;
    if (g) lk_drop(g);
    u64 clunks4 = g_clunk_seen;
    teardown(root);

    TEST_ASSERT(p_open == own, "control: the open charges its Proc");
    TEST_ASSERT(cached, "a map of it is cached");
    TEST_ASSERT(p_unmapped == own, "mapped and unmapped, the file still open: still charged");
    TEST_ASSERT(p_closed == NULL, "closed: only the cache is left, charged to nobody");
    TEST_ASSERT(bound, "with the fid still bound");
    TEST_EXPECT_EQ(clunks, 0ull, "and no Tclunk sent");
    TEST_EXPECT_EQ(n, 1, "the reclaim gives it back");
    TEST_EXPECT_EQ(clunks2, 1ull, "with one Tclunk");
    TEST_ASSERT(!bound2, "which lets the fid go");
    TEST_ASSERT(g != NULL && cached2, "a second file, mapped and cached");
    TEST_EXPECT_EQ(n2, 0, "a reclaim under an open file gives nothing back");
    TEST_ASSERT(p_evicted == own, "and leaves the charge where it was");
    TEST_EXPECT_EQ(clunks3, 0ull, "and the fid alone");
    TEST_EXPECT_EQ(clunks4, 1ull, "which the file's own close clunks");
}

// A cached open holds more fids than its own: the one a lock bound, the read
// fid beside it, and the directory it was opened from. All go to the kernel
// together, the directory's only once nothing else holds that either.
static void image_every_fid_body(struct Spoor *root, bool other) {
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 11 + 3);
    struct Thread *t = current_thread();
    void *own = t && t->proc ? proc_fid_payer(t->proc) : NULL;
    struct Spoor *dir = spoor_clone(root);
    TEST_ASSERT(own != NULL && dir != NULL, "a payer, and a directory handle");
    struct Walkqid *w = dev9p.walk(root, dir, NULL, 0);
    if (!w) { dir->aux = NULL; spoor_unref(dir); }
    TEST_ASSERT(w != NULL, "walked");
    walkqid_free(w);
    u32 dfid = dev9p_priv_of(dir)->fid;
    struct Spoor *co = co_loose_mint(dir, data, (u32)sizeof(data), 0x77);
    TEST_ASSERT(co != NULL, "a loose cached open from it");
    g_ga_gen = 0x77;
    TEST_EXPECT_EQ((s64)dev9p.lock_sync(co), 0ll, "a lock's ACQUIRE");
    struct dev9p_priv *cp = dev9p_priv_of(co);
    u32 kfid = cp->co_kfid, rfid = cp->co_rfid;
    TEST_ASSERT(kfid != P9_NOFID && rfid != P9_NOFID && kfid != rfid, "binds two fids");
    TEST_ASSERT(cp->co_start == dir, "and the open holds its directory");
    TEST_ASSERT(image_map_once(co), "mapped, cached and unmapped");

    // The directory's own handle closes; `other` says something else holds it.
    if (!other) spoor_clunk(dir);
    TEST_ASSERT(fid_payer_of(kfid) == own && fid_payer_of(rfid) == own &&
                fid_payer_of(dfid) == own, "all three are charged while the file is open");
    g_clunk_seen = 0;
    u64 freed0 = spoor_total_freed();
    spoor_clunk(co);
    TEST_ASSERT(fid_payer_of(kfid) == NULL, "closed: the lock's fid is the kernel's");
    TEST_ASSERT(fid_payer_of(rfid) == NULL, "and the read fid");
    if (other) {
        TEST_ASSERT(fid_payer_of(dfid) == own, "but not a directory something else still holds");
        spoor_clunk(dir);
    }
    TEST_ASSERT(fid_payer_of(dfid) == NULL, "and the directory's, once only the file holds it");
    TEST_ASSERT(fid_is_bound(kfid) && fid_is_bound(rfid) && fid_is_bound(dfid), "all still bound");
    TEST_EXPECT_EQ((u64)g_clunk_seen, 0ull, "with nothing on the wire");
    TEST_EXPECT_EQ(spoor_total_freed() - freed0, 0ull, "and both opens kept");
    TEST_EXPECT_EQ(image_cache_reclaim_dev(dev9p.dc, fx_client()->spoor_devno), 1, "the reclaim closes the file");
    TEST_ASSERT(!fid_is_bound(kfid) && !fid_is_bound(rfid), "and clunks its fids");
    TEST_EXPECT_EQ(spoor_total_freed() - freed0, 2ull, "and lets go of the directory");
    (void)p9_client_reader_pump_ready(fx_client());
}

void test_dev9p_image_hands_over_every_fid(void) {
    for (int i = 0; i < 2; i++) {
        image_cache_evict_idle_for_test();
        struct Spoor *root = make_open_client_and_root();
        TEST_ASSERT(root != NULL, "root");
        image_every_fid_body(root, i == 1);
        image_cache_evict_idle_for_test();
        lock_wire_reset();
        larder_destroy(&fx_client()->larder);
        __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
        teardown(root);
    }
}

// The directory a loose open was made from can be a mounted root, which the resolver stands on
// by a loan of the mount's source (spoor_lend). The loan goes back with the lookup. The open
// keeps the source, and closing the mapped file hands the source's fid over with its own.
void test_dev9p_open_through_a_mount_keeps_its_source(void) {
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 3 + 5);
    image_cache_evict_idle_for_test();
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Thread *t = current_thread();
    void *own = t && t->proc ? proc_fid_payer(t->proc) : NULL;
    const char *tree[1] = { "s" }, *at[2] = { "c", "d" };
    g_wga_type_ov = P9_QTDIR;
    g_wga_path_base = 0x40;                      // s: 0x40
    struct Spoor *src = share_bind(root, tree, 1);
    g_wga_path_base = 0x60;                      // c: 0x60, d: 0x61
    struct Spoor *mp  = share_bind(root, at, 2);
    g_wga_type_ov = 0;
    g_wga_path_base = 0x20;                      // fileA: 0x20
    struct Proc *p = proc_alloc();
    if (p) {
        p->caps      = CAP_DAC_OVERRIDE;         // the fake's modes let nobody search
        p->territory = territory_alloc();
    }
    bool mounted = src && mp && p && p->territory && mount(p->territory, src, mp, 0) == 0;
    int err = 0;
    struct Spoor *f = NULL;
    if (mounted) {
        co_loose_prime(src, data, (u32)sizeof(data), 0x77);
        fx_client()->loose = true;
        f = stalk_err(p, mp, "fileA", 5, STALK_OPEN, 0, &err);
        fx_client()->loose = false;
    }
    struct dev9p_priv *fp = f ? dev9p_priv_of(f) : NULL;
    u32  sfid   = src ? dev9p_priv_of(src)->fid : P9_NOFID;
    bool loose  = fp && fp->cached_open && fp->fid == P9_NOFID;
    bool source = loose && fp->co_start == src;
    // The file is all that holds the source from here on.
    if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); }
    if (src) spoor_clunk(src);
    if (mp) spoor_clunk(mp);
    bool  cached = source && image_map_once(f);
    void *open   = source ? fid_payer_of(sfid) : NULL;
    if (f) spoor_clunk(f);
    void *closed = source ? fid_payer_of(sfid) : own;
    bool  bound  = source && fid_is_bound(sfid);
    int   n      = source ? image_cache_reclaim_dev(dev9p.dc, fx_client()->spoor_devno) : 0;
    image_cache_evict_idle_for_test();
    lock_wire_reset();
    larder_destroy(&fx_client()->larder);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);

    TEST_ASSERT(mounted, "premise: s, mounted on c/d");
    TEST_EXPECT_EQ((u64)err, 0ull, "the file opens through the mount");
    TEST_ASSERT(loose, "premise: from the cache, with no fid of its own");
    TEST_ASSERT(source, "and it keeps the mount's source, not the loan the lookup stood on");
    TEST_ASSERT(cached, "mapped, cached and unmapped");
    TEST_ASSERT(own != NULL && open == own, "the source's fid is its walker's while the file is open");
    TEST_ASSERT(closed == NULL, "and the kernel's once only the cache holds the file");
    TEST_ASSERT(bound, "still bound");
    TEST_EXPECT_EQ(n, 1, "the reclaim closes the file");
}

// A loose cached open owns no fid and holds the directory it was opened from: when
// a reclaim closes the last hold on it, that directory's close parks a fid. The
// same reclaim gives it back, so a walk that is allowed one pass is not refused
// over a fid its own pass parked.
static void reclaim_dir_body(struct Spoor *root) {
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 7 + 1);
    const char  *names[1] = { "d" };
    const size_t lens[1]  = { 1 };
    struct t_stat sts[1];
    g_wga_type_ov = P9_QTDIR; g_wga_path_base = 0x60;
    struct Spoor *dir = spoor_clone(root);
    struct Walkqid *w = dir ? dev9p.walk_attrs(root, dir, names, lens, 1, sts) : NULL;
    bool walked = w && w->spoor == dir;
    g_wga_type_ov = 0; g_wga_path_base = 0x20;
    if (w) walkqid_free(w);
    if (dir && !walked) { dir->aux = NULL; spoor_unref(dir); }
    TEST_ASSERT(walked, "a directory, walked and not opened");
    u32 dfid = dev9p_priv_of(dir)->fid;
    struct Spoor *co = co_loose_mint(dir, data, (u32)sizeof(data), 0x77);
    if (!co) spoor_clunk(dir);
    TEST_ASSERT(co != NULL, "a loose cached open from it");
    bool cached = image_map_once(co);
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    spoor_clunk(co);
    spoor_clunk(dir);
    struct p9_session *s = &fx_client()->session;
    u64 parked0 = (u64)p9_session_n_parked_fids(s);
    bool bound0 = fid_is_bound(dfid);
    g_clunk_seen = 0;
    int n = dev9p_reclaim(fx_client(), NULL, /*exempt=*/false);
    u64 parked1 = (u64)p9_session_n_parked_fids(s);
    bool bound1 = fid_is_bound(dfid);
    (void)p9_client_reader_pump_ready(fx_client());
    TEST_ASSERT(cached, "mapped, cached and unmapped");
    TEST_ASSERT(parked0 == 0 && bound0, "premise: only the entry holds the directory: bound, not parked");
    TEST_EXPECT_EQ(n, 2, "the reclaim closes the file and gives back the directory's fid");
    TEST_EXPECT_EQ(parked1, 0ull, "and leaves nothing parked");
    TEST_ASSERT(!bound1, "the directory's fid is on its way out");
    TEST_EXPECT_EQ((u64)g_clunk_seen, 1ull, "with one Tclunk");
}

void test_dev9p_reclaim_gives_back_a_kept_opens_directory(void) {
    image_cache_evict_idle_for_test();
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    reclaim_dir_body(root);
    image_cache_evict_idle_for_test();
    lock_wire_reset();
    larder_destroy(&fx_client()->larder);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);
}

// The walk is a hint, checked: it binds only the same file. A name that no longer
// resolves binds nothing; a name that reaches another generation or another
// number, or a server that will not say, gets its fid back. Each answers ESTALE
// and sends no lock, the snapshot keeps serving, and a later walk may still bind.
// A file the Larder knows no generation for is never minted loose at all.
static void cached_open_loose_stale_body(struct Spoor *root) {
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 9 + 2);
    struct Spoor *co = co_loose_mint(root, data, (u32)sizeof(data), 0x77);
    TEST_ASSERT(co != NULL, "a loose cached open");
    struct dev9p_priv *cp = dev9p_priv_of(co);
    TEST_ASSERT(cp != NULL, "priv");
    int err = 0;
    u8 buf[16];

    // Renamed or unlinked: the name is gone.
    lock_wire_reset();
    g_ga_gen = 0x77; g_wga_seen = 0; g_clunk_seen = 0;
    g_wga_lerror_ecode = T_E_NOENT;
    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_RD, 0, 0, NULL), (s64)-T_E_STALE,
                   "a run that no longer resolves: ESTALE");
    TEST_EXPECT_EQ((u64)g_wga_seen, 1ull, "after one walk");
    TEST_EXPECT_EQ((u64)g_tlock_seen, 0ull, "no lock sent");
    TEST_EXPECT_EQ((u64)g_clunk_seen, 0ull, "nothing bound, nothing to clunk");
    TEST_EXPECT_EQ((u64)cp->co_kfid, (u64)P9_NOFID, "no fid kept");
    TEST_EXPECT_EQ((s64)dev9p.read(co, buf, (long)sizeof(buf), 0), 16ll, "the snapshot serves");
    TEST_ASSERT(buf[0] == data[0] && buf[15] == data[15], "its bytes");

    // The other answers that mean the name no longer reaches the file.
    g_wga_lerror_ecode = T_E_NOTDIR;
    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_RD, 0, 0, NULL), (s64)-T_E_STALE,
                   "a directory on the run replaced by a file: ESTALE");
    g_wga_lerror_ecode = T_E_STALE;
    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_RD, 0, 0, NULL), (s64)-T_E_STALE,
                   "a dead walk start: ESTALE");

    // A wire that failed says nothing about the file, and must not read as a
    // file that moved: a peer's ESTALE lets a take stand under its snapshot.
    g_wga_lerror_ecode = T_E_IO;
    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_RD, 0, 0, NULL), (s64)-T_E_NOLCK,
                   "a walk the wire failed: a lock answers ENOLCK");
    g_wga_lerror_ecode = T_E_IO;
    TEST_EXPECT_EQ((s64)dev9p.lock_sync(co), (s64)-T_E_NOLCK,
                   "an ACQUIRE refuses its take");
    g_wga_lerror_ecode = T_E_IO;
    TEST_EXPECT_EQ((s64)dev9p.wstat_native(co, T_WSTAT_MODE, 0644, 0, 0, 0, NULL), (s64)-T_E_IO,
                   "a wstat answers EIO");
    TEST_EXPECT_EQ((u64)g_tlock_seen, 0ull, "no lock sent");
    TEST_EXPECT_EQ((u64)cp->co_kfid, (u64)P9_NOFID, "no fid kept");

    // Replaced: the name reaches a new file at the same reused number.
    g_ga_gen = 0x78; g_wga_seen = 0; g_clunk_seen = 0; g_clunk_fid_n = 0;
    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_RD, 0, 0, NULL), (s64)-T_E_STALE,
                   "another generation at this number: ESTALE");
    TEST_EXPECT_EQ((u64)g_clunk_seen, 1ull, "the walk's fid goes back");
    TEST_EXPECT_EQ((u64)g_clunk_fids[0], (u64)g_wga_newfid, "that one");
    TEST_EXPECT_EQ((u64)g_tlock_seen, 0ull, "no lock sent");
    (void)p9_client_reader_pump_ready(fx_client());

    // A lock call's other doors answer the same.
    g_ga_gen = 0x78; g_clunk_seen = 0;
    TEST_ASSERT(dev9p.lock_owner(co, &err) == NULL, "no Proc owner");
    TEST_EXPECT_EQ((s64)err, (s64)-T_E_STALE, "ESTALE");
    TEST_EXPECT_EQ((s64)dev9p.lock_sync(co), (s64)-T_E_STALE,
                   "an ACQUIRE: ESTALE");
    TEST_EXPECT_EQ((u64)cp->co_rfid, (u64)P9_NOFID, "no read fid");
    (void)p9_client_reader_pump_ready(fx_client());

    // A server that does not report the generation cannot prove the file.
    g_ga_gen = 0x77; g_wga_no_gen = true; g_clunk_seen = 0;
    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_RD, 0, 0, NULL), (s64)-T_E_STALE,
                   "no generation in the answer: ESTALE");
    TEST_EXPECT_EQ((u64)g_clunk_seen, 1ull, "the fid goes back");
    g_wga_no_gen = false;
    (void)p9_client_reader_pump_ready(fx_client());

    // Another number under the name.
    u64 path0 = cp->co_stat.qid_path;
    cp->co_stat.qid_path = path0 + 1;
    g_clunk_seen = 0;
    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_RD, 0, 0, NULL), (s64)-T_E_STALE,
                   "another number: ESTALE");
    TEST_EXPECT_EQ((u64)g_clunk_seen, 1ull, "the fid goes back");
    cp->co_stat.qid_path = path0;
    (void)p9_client_reader_pump_ready(fx_client());

    // The control, one variable away: the file is back, and the same call binds.
    g_tlock_seen = 0;
    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_RD, 0, 0, NULL), 0ll,
                   "the same file at the name again: the take stands");
    TEST_EXPECT_EQ((u64)g_tlock_seen, 1ull, "on the wire");
    TEST_EXPECT_EQ((u64)g_tlock_fid, (u64)cp->co_kfid, "on the fid that walk bound");
    spoor_clunk(co);
    (void)p9_client_reader_pump_ready(fx_client());

    // No known generation: the normal path, and no wire from this one.
    const char *names[1] = { "fileA" };
    size_t lens[1] = { 5 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    struct larder *l = &fx_client()->larder;

    // An opened base: a server refuses a walk from it, so a loose open could
    // never bind. The control, one variable away, mints from the same state.
    co = co_loose_mint(root, data, (u32)sizeof(data), 0x77);
    TEST_ASSERT(co != NULL, "fixture: a loose cached open primes the Larder");
    spoor_clunk(co);
    (void)p9_client_reader_pump_ready(fx_client());
    root->flag |= COPEN;
    fx_client()->loose = true;
    co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    fx_client()->loose = false;
    root->flag &= ~(u32)COPEN;
    TEST_ASSERT(co == NULL, "an opened base mints no loose cached open");
    if (co) spoor_clunk(co);
    fx_client()->loose = true;
    co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    fx_client()->loose = false;
    TEST_ASSERT(co != NULL, "control: an unopened base does");
    if (co) spoor_clunk(co);
    (void)p9_client_reader_pump_ready(fx_client());

    g_wga_no_gen = true;
    co_prime(root, "fileA", 5);
    g_wga_no_gen = false;
    larder_page_install(l, larder_gen_snapshot(l), 0x20, 0, 0, data, (u32)sizeof(data));
    g_wga_seen = 0;
    fx_client()->loose = true;
    co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    fx_client()->loose = false;
    TEST_ASSERT(co == NULL, "a file of no known generation is not minted loose");
    TEST_EXPECT_EQ((u64)g_wga_seen, 0ull, "and costs no wire");
    if (co) spoor_clunk(co);
}

void test_dev9p_cached_open_loose_stale(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    cached_open_loose_stale_body(root);
    g_wga_no_gen = false;
    lock_wire_reset();
    larder_destroy(&fx_client()->larder);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);
}

// Votes M27, M31: a loose cached open samples the file's lost runs at its mint,
// under the generation the Larder keeps, so a loss told before it is not told to
// it, and neither is a loss of another generation. The control, one variable away
// (nobody told the loss): its first fsync is told.
void test_dev9p_m31_cached_mint_samples_by_generation(void) {
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 7 + 3);
    for (u32 i = 0; i < 3; i++) {
        bool told = i == 0, other = i == 2;
        struct Spoor *root = make_open_client_and_root();
        TEST_ASSERT(root != NULL, "root");
        dev9p_wb_test_loss_gen(fx_client(), 0x20u, other ? 0x78u : 0x77u, -T_E_IO);
        struct Spoor *a = told ? co_loose_mint(root, data, (u32)sizeof(data), 0x77) : NULL;
        int fa = a ? dev9p.fsync(a, 0) : 1;
        if (a) { spoor_clunk(a); (void)p9_client_reader_pump_ready(fx_client()); }
        struct Spoor *co = co_loose_mint(root, data, (u32)sizeof(data), 0x77);
        struct dev9p_priv *cp = co ? dev9p_priv_of(co) : NULL;
        bool named = cp && cp->cached_open &&
                     __atomic_load_n(&cp->lock_ident, __ATOMIC_ACQUIRE) == DEV9P_IDENT_GEN;
        int f1 = co ? dev9p.fsync(co, 0) : 1;
        int f2 = co ? dev9p.fsync(co, 0) : 1;
        if (co) { spoor_clunk(co); (void)p9_client_reader_pump_ready(fx_client()); }
        g_wga_no_gen = false;
        lock_wire_reset();
        larder_destroy(&fx_client()->larder);
        __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
        teardown(root);

        TEST_ASSERT(named, "a loose cached open, named by the Larder's generation");
        if (told) {
            TEST_EXPECT_EQ((u64)(s64)fa, (u64)(s64)-T_E_IO, "premise: an earlier cached open is told the loss");
            TEST_EXPECT_EQ((u64)(s64)f1, 0ull, "one minted after the loss was told hears nothing");
        } else if (other) {
            TEST_EXPECT_EQ((u64)(s64)f1, 0ull, "a loss of another generation is not told to it");
        } else {
            TEST_EXPECT_EQ((u64)(s64)f1, (u64)(s64)-T_E_IO, "CONTROL: nobody told it: its fsync is told");
            TEST_EXPECT_EQ((u64)(s64)f2, 0ull, "CONTROL: once");
        }
    }
}

// fchmod and futimens through a read-only descriptor of a loose cached open:
// the wstat binds, and the fstat after it asks the server through that fid with
// the snapshot's size. Before the bind, fstat costs no wire. If the file moved,
// the wstat answers ESTALE.
static void cached_open_loose_wstat_body(struct Spoor *root) {
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 3 + 4);
    struct Spoor *co = co_loose_mint(root, data, (u32)sizeof(data), 0x77);
    TEST_ASSERT(co != NULL, "a loose cached open");
    struct dev9p_priv *cp = dev9p_priv_of(co);
    TEST_ASSERT(cp != NULL, "priv");
    struct t_stat st;
    lock_wire_reset();
    g_ga_gen = 0x77; g_wga_seen = 0;
    u32 ga0 = g_tgetattr_seen;
    TEST_EXPECT_EQ((s64)dev9p.stat_native(co, &st), 0ll, "fstat before any bind");
    TEST_EXPECT_EQ(g_tgetattr_seen, ga0, "serves the open-time stat");
    TEST_EXPECT_EQ(st.size, 0x200ull, "its size");
    TEST_EXPECT_EQ((u64)g_wga_seen, 0ull, "with no walk");

    g_wga_lerror_ecode = T_E_NOENT;
    TEST_EXPECT_EQ((s64)dev9p.wstat_native(co, T_WSTAT_MODE, 0644, 0, 0, 0, NULL),
                   (s64)-T_E_STALE, "a wstat when the name is gone: ESTALE");
    g_setattr_fid = P9_NOFID;
    TEST_EXPECT_EQ((s64)dev9p.wstat_native(co, T_WSTAT_MODE, 0644, 0, 0, 0, NULL), 0ll,
                   "a wstat when it resolves");
    TEST_ASSERT(cp->co_kfid != P9_NOFID, "binds");
    TEST_EXPECT_EQ((u64)g_setattr_fid, (u64)cp->co_kfid, "and goes on that fid");
    ga0 = g_tgetattr_seen;
    TEST_EXPECT_EQ((s64)dev9p.stat_native(co, &st), 0ll, "fstat after the wstat");
    TEST_EXPECT_EQ(g_tgetattr_seen, ga0 + 1u, "asks the server");
    TEST_EXPECT_EQ(st.size, 0x200ull, "with the snapshot's size, not the server's 0x100");
    spoor_clunk(co);
    (void)p9_client_reader_pump_ready(fx_client());
}

// A wstat is judged by the file's owner now. The open-time stat a loose cached
// open's fstat serves may name a former owner: root chowned the file away, and
// the descriptor outlived the chown. The fake's walk reports uid 0x1111.
static void cached_open_loose_wstat_authority_body(struct Spoor *root) {
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 7 + 5);
    struct Spoor *co = co_loose_mint(root, data, (u32)sizeof(data), 0x77);
    TEST_ASSERT(co != NULL, "a loose cached open");
    struct dev9p_priv *cp = dev9p_priv_of(co);
    TEST_ASSERT(cp != NULL, "priv");
    cp->co_stat.uid = 0x9999u;
    // Another session did the chown, so the Larder still names the former owner
    // too. Only the bind's walk knows.
    u64 former_gen = 0x77;
    larder_attr_install(&fx_client()->larder, larder_gen_snapshot(&fx_client()->larder),
                        cp->co_stat.qid_path, cp->co_stat.qid_vers, &cp->co_stat, &former_gen);
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->principal_id = 0x9999u;
    p->primary_gid  = 0x9999u;
    p->caps         = 0;
    hidx_t fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, co);
    TEST_ASSERT(fd >= 0, "handle_alloc");
    g_ga_gen = 0x77;
    g_setattr_valid = g_setattr_mode = 0xdeadbeefu;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_MODE, 0640u, 0, 0, 0, NULL),
                   -(s64)T_E_ACCES, "the owner at open is refused once the file is another's");
    TEST_EXPECT_EQ(g_setattr_valid, 0xdeadbeefu, "and no Tsetattr was sent");
    TEST_ASSERT(cp->co_kfid != P9_NOFID, "the wstat bound before it judged");
    // The control, one variable away: the file's owner now, through the same fd.
    p->principal_id = 0x1111u;
    TEST_EXPECT_EQ(sys_wstat_for_proc(p, fd, T_WSTAT_MODE, 0640u, 0, 0, 0, NULL), 0ll,
                   "the owner now is admitted");
    TEST_EXPECT_EQ(g_setattr_mode, 0640u, "and the mode reached the wire");
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    (void)p9_client_reader_pump_ready(fx_client());
}

// A close returns with its fid's locks gone: the clunk that would release them
// does not wait, and a server's workers may serve the next request first.
static void lock_close_expect_unlock(u32 fid, const char *what) {
    TEST_EXPECT_EQ(g_tlock_seen, 1u, what);
    TEST_EXPECT_EQ((u64)g_tlock_type, (u64)P9_LOCK_TYPE_UNLCK, "an unlock");
    TEST_EXPECT_EQ(g_tlock_start, 0ull, "of the whole file");
    TEST_EXPECT_EQ(g_tlock_len, 0ull, "to its end");
    TEST_EXPECT_EQ(g_tlock_fid, fid, "on the lock fid");
    TEST_ASSERT(g_clunk_seen >= 1u && g_tlock_last_seq < g_clunk_last_seq, "before its Tclunk");
}

static void lock_close_releases_body(struct Spoor *root) {
    // Never asked for a lock: the control one variable away.
    struct Spoor *f = lk_open_file(root);
    TEST_ASSERT(f != NULL, "open fileA");
    lock_wire_reset(); g_clunk_seen = 0;
    lk_close(f);
    TEST_EXPECT_EQ(g_clunk_seen, 1u, "a close clunks");
    TEST_EXPECT_EQ(g_tlock_seen, 0u, "and with no lock granted sends no unlock");

    // Granted and still held.
    f = lk_open_file(root);
    TEST_ASSERT(f != NULL, "open fileA");
    u32 fid = dev9p_priv_of(f)->fid;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 10, 5, NULL), 0ll, "a take");
    lock_wire_reset(); g_clunk_seen = 0;
    lk_close(f);
    lock_close_expect_unlock(fid, "the close sends one unlock");

    // Refused: nothing was granted.
    f = lk_open_file(root);
    TEST_ASSERT(f != NULL, "open fileA");
    lock_wire_reset();
    g_tlock_status = P9_LOCK_BLOCKED;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, NULL), (s64)-T_E_AGAIN, "a refused take");
    lock_wire_reset(); g_clunk_seen = 0;
    lk_close(f);
    TEST_EXPECT_EQ(g_tlock_seen, 0u, "a refused take leaves nothing to unlock");

    // A failed take: EIO is what a death's abandon answers, and the server may
    // have granted it. EINTR is flush(5)'s: never applied.
    f = lk_open_file(root);
    TEST_ASSERT(f != NULL, "open fileA");
    lock_wire_reset();
    g_tlock_fail_ecode = T_E_IO;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, NULL), (s64)-T_E_IO, "an unknown take");
    lock_wire_reset(); g_clunk_seen = 0;
    fid = dev9p_priv_of(f)->fid;
    lk_close(f);
    lock_close_expect_unlock(fid, "an unknown take costs one unlock");
    f = lk_open_file(root);
    TEST_ASSERT(f != NULL, "open fileA");
    lock_wire_reset();
    g_tlock_fail_ecode = P9_E_INTR;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, NULL), (s64)-T_E_INTR, "a cancelled take");
    lock_wire_reset(); g_clunk_seen = 0;
    lk_close(f);
    TEST_EXPECT_EQ(g_tlock_seen, 0u, "a cancelled take leaves nothing to unlock");

    // A last reference with no last close before it can fall on any thread (an
    // image eviction, a reap), and this live one is as good as any: it never
    // waits, and leaves the lock to the clunk.
    f = lk_open_file(root);
    TEST_ASSERT(f != NULL, "open fileA");
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, NULL), 0ll, "a take");
    lock_wire_reset(); g_clunk_seen = 0;
    lk_drop(f);
    TEST_EXPECT_EQ(g_tlock_seen, 0u, "a last reference sends no unlock");
    TEST_EXPECT_EQ(g_clunk_seen, 1u, "its clunk still goes");

    // A holder that is no descriptor (a read-only map's, a mount's): the last
    // close releases the lock all the same, and the fid stays with the holder.
    f = lk_open_file(root);
    TEST_ASSERT(f != NULL, "open fileA");
    fid = dev9p_priv_of(f)->fid;
    TEST_EXPECT_EQ((s64)dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, NULL), 0ll, "a take");
    spoor_ref(f);
    lock_wire_reset(); g_clunk_seen = 0;
    TEST_EXPECT_EQ((s64)dev9p.fd_close(f, true), 0ll, "the last close");
    TEST_EXPECT_EQ(g_tlock_seen, 1u, "sends one unlock with the holder alive");
    TEST_EXPECT_EQ((u64)g_tlock_type, (u64)P9_LOCK_TYPE_UNLCK, "an unlock");
    TEST_EXPECT_EQ(g_tlock_fid, fid, "on the lock fid");
    TEST_EXPECT_EQ(g_clunk_seen, 0u, "and no clunk: the holder has the fid");
    TEST_EXPECT_EQ((s64)dev9p.fd_close(f, true), 0ll, "run again, as a lost take's recheck runs it");
    TEST_EXPECT_EQ(g_tlock_seen, 1u, "with no lock left to release");
    lk_drop(f);
    TEST_EXPECT_EQ(g_clunk_seen, 0u, "one reference down, no clunk");
    lk_drop(f);
    TEST_EXPECT_EQ(g_clunk_seen, 1u, "the holder's drop clunks");
    TEST_EXPECT_EQ(g_tlock_seen, 1u, "and sends no second unlock");

    // The attach root: the session owns its fid and no close clunks it, so only
    // the last close can release what it holds.
    fid = dev9p_priv_of(root)->fid;
    TEST_EXPECT_EQ((s64)dev9p.lock(root, SYS_FILE_LOCK_RD, 0, 0, NULL), 0ll, "a take on the root");
    lock_wire_reset(); g_clunk_seen = 0;
    TEST_EXPECT_EQ((s64)dev9p.fd_close(root, true), 0ll, "the root's last close");
    TEST_EXPECT_EQ(g_tlock_seen, 1u, "sends one unlock");
    TEST_EXPECT_EQ((u64)g_tlock_type, (u64)P9_LOCK_TYPE_UNLCK, "an unlock");
    TEST_EXPECT_EQ(g_tlock_fid, fid, "on the session's root fid");
    TEST_EXPECT_EQ(g_clunk_seen, 0u, "and no Tclunk");

    // The Proc's owner, which a close of any descriptor or the exit drops.
    f = lk_open_file(root);
    TEST_ASSERT(f != NULL, "open fileA");
    int err = 0;
    struct Spoor *o = dev9p.lock_owner(f, &err);
    TEST_ASSERT(o != NULL, "a Proc owner");
    fid = dev9p_priv_of(o)->fid;
    TEST_EXPECT_EQ((s64)dev9p.lock(o, SYS_FILE_LOCK_WR, 0, 0, NULL), 0ll, "its take");
    lock_wire_reset(); g_clunk_seen = 0;
    lk_close(o);
    lock_close_expect_unlock(fid, "its close sends one unlock");
    lk_close(f);

    // A loose cached open's bound fid.
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 9 + 2);
    struct Spoor *co = co_loose_mint(root, data, (u32)sizeof(data), 0x77);
    TEST_ASSERT(co != NULL, "a loose cached open");
    g_ga_gen = 0x77;
    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_RD, 0, 0, NULL), 0ll, "its take binds");
    fid = dev9p_priv_of(co)->co_kfid;
    lock_wire_reset(); g_clunk_seen = 0;
    lk_close(co);
    lock_close_expect_unlock(fid, "its close sends one unlock");
    lock_wire_reset();
}

// A multi-name Twalkgetattr that fails with anything but a miss does not say at
// which name, so the Dev answers "walk them one by one", and latches nothing: the
// server speaks the op. One name has no such doubt, and a miss is a first-name
// miss on every server.
void test_dev9p_wga_failure_at_an_unknown_name(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    const char *names[2] = { "a", "b" };
    const size_t lens[2] = { 1, 1 };
    struct t_stat sts[2];

    struct Spoor *nc = spoor_clone(root);
    TEST_ASSERT(nc != NULL, "a clone");
    g_wga_lerror_ecode = T_E_IO;
    struct Walkqid *w = dev9p.walk_attrs(root, nc, names, lens, 2, sts);
    TEST_ASSERT(w == DEV_WALK_ATTRS_UNSUPPORTED, "two names, EIO: walk them one by one");
    TEST_ASSERT(!fx_client()->wga_unsupported, "and the server's ability is not latched");
    if (w && w != DEV_WALK_ATTRS_UNSUPPORTED) walkqid_free(w);

    g_wga_lerror_ecode = T_E_NOENT;
    w = dev9p.walk_attrs(root, nc, names, lens, 2, sts);
    TEST_ASSERT(w == NULL, "two names, ENOENT: a miss at the first");

    g_wga_lerror_ecode = T_E_IO;
    w = dev9p.walk_attrs(root, nc, names, lens, 1, sts);
    TEST_ASSERT(w == NULL, "one name, EIO: that name failed");

    g_wga_lerror_ecode = T_E_NOSYS;
    w = dev9p.walk_attrs(root, nc, names, lens, 2, sts);
    TEST_ASSERT(w == DEV_WALK_ATTRS_UNSUPPORTED, "ENOSYS: the same answer");
    TEST_ASSERT(fx_client()->wga_unsupported, "which does latch");

    g_wga_lerror_ecode = 0;
    fx_client()->wga_unsupported = false;
    nc->aux = NULL;
    spoor_unref(nc);
    teardown(root);
}

// The order the unlock's meaning rests on: the run lands, the lock goes, the fid
// goes.
void test_dev9p_lock_close_order(void) {
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 256; i++) chunk[i] = wb_pat(i);
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    long tk = dev9p.lock(f, SYS_FILE_LOCK_WR, 0, 0, NULL);
    lock_wire_reset(); wb_wire_reset(); g_clunk_seen = 0;
    long st = dev9p.write(f, chunk, 256, 0);
    u32  w0 = g_twrite_seen;
    lk_close(f);
    u32  w1 = g_twrite_seen, l1 = g_tlock_seen, c1 = g_clunk_seen;
    u32  ws = g_twrite_last_seq, ls = g_tlock_last_seq, cs = g_clunk_last_seq;
    lock_wire_reset();
    wb_test_end(root);

    TEST_EXPECT_EQ((s64)tk, 0ll, "the take");
    TEST_EXPECT_EQ((u64)st, 256ull, "the write");
    TEST_EXPECT_EQ((u64)w0, 0ull, "stays staged");
    TEST_EXPECT_EQ((u64)w1, 1ull, "the close lands it");
    TEST_EXPECT_EQ((u64)l1, 1ull, "sends one unlock");
    TEST_EXPECT_EQ((u64)c1, 1ull, "and one clunk");
    TEST_ASSERT(ws < ls, "the run lands before the unlock");
    TEST_ASSERT(ls < cs, "and the unlock goes before the clunk");
}

// A map or a mount can hold a Spoor long after its last close, and a read-only
// map's pin outlives the Proc. close(2) still lands the run and gives back its
// budget share; what the holder writes later goes straight through.
void test_dev9p_wb_last_close_with_holder(void) {
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 512; i++) chunk[i] = wb_pat(i);
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    wb_wire_reset();
    u64  budget0 = dev9p_wb_budget_used();
    long st      = dev9p.write(f, chunk, 256, 0);
    u32  w0      = g_twrite_seen;
    spoor_ref(f);                  // a read-only map's
    g_clunk_seen = 0;
    int  frc     = dev9p.fd_close(f, true);
    u32  w1      = g_twrite_seen;
    u32  len1    = g_twrite_cap_len;
    u32  c1      = g_clunk_seen;
    u64  budget1 = dev9p_wb_budget_used();
    long wt      = dev9p.write(f, chunk + 256, 256, 256);
    u32  w2      = g_twrite_seen;
    spoor_clunk(f);
    u32  c2      = g_clunk_seen;
    spoor_clunk(f);
    u32  c3      = g_clunk_seen;
    wb_test_end(root);

    TEST_EXPECT_EQ((u64)st, 256ull, "a stage");
    TEST_EXPECT_EQ((u64)w0, 0ull, "nothing on the wire");
    TEST_EXPECT_EQ((s64)frc, 0ll, "the last close returns 0");
    TEST_EXPECT_EQ((u64)w1, 1ull, "having landed the run with the holder alive");
    TEST_EXPECT_EQ((u64)len1, 256ull, "all of it");
    TEST_EXPECT_EQ((u64)c1, 0ull, "and no clunk: the holder has the fid");
    TEST_EXPECT_EQ(budget1, budget0, "and the run's budget share came back");
    TEST_EXPECT_EQ((u64)wt, 256ull, "the holder's write succeeds");
    TEST_EXPECT_EQ((u64)w2, 2ull, "and goes straight through");
    TEST_EXPECT_EQ((u64)c2, 0ull, "one reference down, no clunk");
    TEST_EXPECT_EQ((u64)c3, 1ull, "the holder's drop clunks");
}

// The wait for another flusher ends at a kill, with the run kept.
void test_dev9p_wb_dying_waiter_leaves_flush_wait(void) {
    u8 *chunk = wb_scratch();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 256; i++) chunk[i] = wb_pat(i);
    struct Spoor *root = NULL;
    struct Spoor *f = wb_make_created(&root);
    TEST_ASSERT(f != NULL, "create");
    struct dev9p_priv *fp = dev9p_priv_of(f);
    wb_wire_reset();
    long st = dev9p.write(f, chunk, 256, 0);
    dev9p_wb_test_flight(f, DEV9P_FLIGHT_BEGINS);     // a peer's, parked on its server
    g_wbd_spoor = f;
    g_wbd_rc    = 0;
    bool started = test_dying_start(&g_wbd_thread, wbd_fsync, NULL, /*dead_now=*/true);
    if (started) TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_wbd_thread));
    bool left = started && test_dying_done(&g_wbd_thread);
    dev9p_wb_test_flight(f, DEV9P_FLIGHT_GIVEN_UP);   // it ends, for a waiter that stayed
    u32 kept = fp->wb_len;
    if (started) {
        TEST_YIELD_UNTIL(test_dying_done(&g_wbd_thread));
        test_dying_reap(&g_wbd_thread);
    }
    u32 seen0 = g_twrite_seen;
    int crc   = d9_close(f);
    u32 seen1 = g_twrite_seen;
    wb_test_end(root);

    TEST_EXPECT_EQ((u64)st, 256ull, "a stage");
    TEST_ASSERT(started, "a dying thread");
    TEST_ASSERT(left, "its wait for the flusher ended at the kill");
    TEST_ASSERT(g_wbd_rc < 0, "and its fsync failed");
    TEST_EXPECT_EQ((u64)kept, 256ull, "the run stayed staged");
    TEST_EXPECT_EQ((u64)seen0, 0ull, "nothing went on the wire");
    TEST_EXPECT_EQ((u64)seen1, 1ull, "the last close landed it");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "and lost nothing");
}

// The rest of the same wait: a flush another thread has in the air. It is one sleep, which the flush's end ends. The append is held then: beside
// the run on the wire, it could reach the server first.
static u8  *g_wbf_chunk;
static long g_wbf_rc;

enum wbf_call {
    WBF_FSYNC, WBF_APPEND, WBF_INSIDE,             // the holder's: a write inside the file
    WBF_UNLOCK, WBF_TRUNCATE, WBF_RING, WBF_CLOSE, WBF_FSTAT,
    WBF_PEER_FSYNC, WBF_PEER_WRITE,                // another open's, by its leg
    WBF_PEER_UNLOCK, WBF_PEER_TAKE, WBF_PEER_CLOSE,
    WBF_CALLS
};
#define WBF_ARG(call) ((void *)(u64)(call))
static struct Spoor *g_wbf_peer;       // that open
static u64           g_wbf_size;       // what the fstat was told

static void wbf_op(void *arg) {
    struct Spoor *f = g_wbd_spoor;
    const u8     *b = g_wbf_chunk + 256;
    switch ((enum wbf_call)(u64)arg) {
    case WBF_FSYNC:      g_wbf_rc = dev9p.fsync(f, 0);                          break;
    case WBF_APPEND:     g_wbf_rc = dev9p.write(f, b, 256, 256);                break;
    case WBF_INSIDE:     g_wbf_rc = dev9p.write(f, b, 256, 0);                  break;
    case WBF_UNLOCK:     g_wbf_rc = dev9p.lock(f, SYS_FILE_LOCK_UN, 0, 0, NULL); break;
    case WBF_TRUNCATE:   g_wbf_rc = dev9p.wstat_native(f, T_WSTAT_SIZE, 0, 0, 0, 0, NULL); break;
    case WBF_RING:       g_wbf_rc = dev9p_loom_register(f);                     break;
    case WBF_CLOSE:      g_wbf_rc = dev9p.fd_close(f, true);                    break;
    case WBF_FSTAT:      { struct t_stat st = {0}; g_wbf_rc = dev9p.stat_landed(f, &st); g_wbf_size = st.size; break; }
    case WBF_PEER_FSYNC: g_wbf_rc = dev9p.fsync(g_wbf_peer, 0);                 break;
    case WBF_PEER_WRITE: g_wbf_rc = dev9p.write(g_wbf_peer, b, 256, 0);         break;
    case WBF_PEER_UNLOCK: g_wbf_rc = dev9p.lock(g_wbf_peer, SYS_FILE_LOCK_UN, 0, 0, NULL); break;
    case WBF_PEER_TAKE:  g_wbf_rc = dev9p.lock(g_wbf_peer, SYS_FILE_LOCK_WR, 0, 0, NULL); break;
    case WBF_PEER_CLOSE:
        dev9p_priv_of(g_wbf_peer)->lock_granted = true;    // a lock it took before the run began
        g_wbf_rc = dev9p.fd_close(g_wbf_peer, true);
        break;
    case WBF_CALLS:      break;
    }
}

static long wbf_noted(void *arg) { wbf_op(arg); return g_wbf_rc; }

static bool g_wbf_there;               // the peer's flush is in the air

static void wbf_peer_ends(void *arg) {
    (void)arg;
    if (__atomic_exchange_n(&g_wbf_there, false, __ATOMIC_ACQ_REL))
        dev9p_wb_test_flight(g_wbd_spoor, DEV9P_FLIGHT_GIVEN_UP);
}

static struct Spoor *wbf_begin(struct Spoor **root, bool peer) {
    g_wbf_peer  = NULL;
    g_wbf_chunk = wb_scratch();
    if (!g_wbf_chunk) return NULL;
    for (u32 i = 0; i < 512; i++) g_wbf_chunk[i] = wb_pat(i);
    struct Spoor *f = wb_make_created(root);
    if (!f) return NULL;
    if (peer && !(g_wbf_peer = m23_peer(*root, 2 /*ORDWR*/))) return NULL;
    wb_wire_reset();
    g_twrite_pat_on = true;
    struct dev9p_priv *fp = dev9p_priv_of(f);
    bool held = dev9p.write(f, g_wbf_chunk, 256, 0) == 256 && fp->wb_len == 256;
    dev9p_wb_test_flight(f, DEV9P_FLIGHT_BEGINS);
    g_wbf_there = true;
    g_wbd_spoor = f;
    g_wbf_rc    = 1;
    return held ? f : NULL;            // a fixture that fails here is not torn down
}

void test_dev9p_wb_flush_wait_sleeps(void) {
    for (u32 i = 0; i < 2; i++) {
        struct Spoor *root = NULL;
        struct Spoor *f = wbf_begin(&root, false);
        TEST_ASSERT(f != NULL, "a held run, and a flush of it in the air");
        struct dev9p_priv *fp = dev9p_priv_of(f);
        u64  s0 = dev9p_wb_flush_sleeps();
        bool started = test_dying_start(&g_wbd_thread, wbf_op, WBF_ARG(i ? WBF_APPEND : WBF_FSYNC),
                                        /*dead_now=*/false);
        struct Rendez r;
        rendez_init(&r);
        if (started) TEST_YIELD_UNTIL_SOFT(dev9p_wb_flush_sleeps() > s0);
        if (started) (void)tsleep(&r, m23_never, NULL, timer_now_ns() + 50000000ull);
        u64  s1    = dev9p_wb_flush_sleeps();
        bool early = started && test_dying_done(&g_wbd_thread);
        u32  seen0 = g_twrite_seen;
        run_lands(fp, false);
        g_wbf_there = false;
        bool done = false;
        if (started) {
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_wbd_thread));
            done = test_dying_done(&g_wbd_thread);
            if (!done) test_dying_kill(&g_wbd_thread);
            TEST_YIELD_UNTIL(test_dying_done(&g_wbd_thread));
            test_dying_reap(&g_wbd_thread);
        }
        u32 seen1 = g_twrite_seen;
        u32 len   = fp->wb_len;
        u64 off   = fp->wb_off;
        int fcc   = d9_close(f);
        u32 seen2 = g_twrite_seen;
        bool pat  = g_twrite_pat_ok;
        wb_test_end(root);

        TEST_ASSERT(started, "a thread a death can reach");
        TEST_EXPECT_EQ(s1 - s0, 1ull, "its call waits for the flush, in one sleep");
        TEST_ASSERT(!early, "for as long as it takes");
        TEST_EXPECT_EQ((u64)seen0, 0ull, "with nothing sent beside it");
        TEST_ASSERT(done, "and no longer");
        TEST_EXPECT_EQ((u64)g_wbf_rc, i ? 256ull : 0ull, "the call succeeds");
        TEST_EXPECT_EQ((u64)seen1, 0ull, "nothing is left to send: the append is held");
        TEST_EXPECT_EQ((u64)len, i ? 256ull : 0ull, "as a run");
        if (i) TEST_EXPECT_EQ(off, 256ull, "of its own");
        TEST_EXPECT_EQ((u64)seen2, i ? 1ull : 0ull, "which the close lands");
        TEST_ASSERT(pat, "as written");
        TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "with nothing lost");
    }
}

// The flush lands, and before the waiter runs the file's writer has the next one in the
// air. A call that observes owes what was written before it: it is over. One that changes
// the file has to find nothing in the air, or a stale chunk could land upon it: it waits
// on. Both forms at each place that chooses one, and by a leg from another open.
void test_dev9p_wb_flush_wait_owes_the_run_it_met(void) {
    static const struct { bool all; u32 sent; const char *what; } want[WBF_CALLS] = {
        [WBF_FSYNC]      = { false, 0, "an fsync" },
        [WBF_INSIDE]     = { true,  1, "a write inside the file" },
        [WBF_UNLOCK]     = { false, 0, "a lock's release" },
        [WBF_TRUNCATE]   = { true,  0, "a truncate" },
        [WBF_RING]       = { true,  0, "a ring's registration" },
        [WBF_CLOSE]      = { true,  0, "the last descriptor's close" },
        [WBF_FSTAT]      = { false, 0, "an fstat" },
        [WBF_PEER_FSYNC] = { false, 0, "another open's fsync" },
        [WBF_PEER_WRITE] = { true,  1, "another open's write" },
        // No descriptor table names the writer: the flight may be its last close's.
        [WBF_PEER_UNLOCK] = { false, 0, "another open's unlock" },
        [WBF_PEER_TAKE]  = { false, 0, "another open's take" },
        [WBF_PEER_CLOSE] = { false, 0, "the close of another open, which gives a lock up" },
    };
    for (u32 i = 0; i < WBF_CALLS; i++) {
        if (!want[i].what) continue;              // an append: held, see above
        struct Spoor *root = NULL;
        struct Spoor *f = wbf_begin(&root, i >= WBF_PEER_FSYNC);
        TEST_ASSERT(f != NULL, "a held run, and a flush of it in the air");
        u64  s0 = dev9p_wb_flush_sleeps();
        u32  tl = g_tlock_seen;
        bool started = test_dying_start(&g_wbd_thread, wbf_op, WBF_ARG(i), /*dead_now=*/false);
        if (started) TEST_YIELD_UNTIL_SOFT(dev9p_wb_flush_sleeps() > s0);
        u32  locks = g_tlock_seen - tl;
        dev9p_wb_test_flight(f, DEV9P_FLIGHT_NEXT);
        if (started) TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_wbd_thread) || dev9p_wb_flush_sleeps() > s0 + 1);
        u64  slept = dev9p_wb_flush_sleeps() - s0;
        bool early = started && test_dying_done(&g_wbd_thread);
        u32  seen0 = g_twrite_seen;
        dev9p_wb_test_flight(f, DEV9P_FLIGHT_LANDS);
        g_wbf_there = false;
        bool done = false;
        if (started) {
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_wbd_thread));
            done = test_dying_done(&g_wbd_thread);
            if (!done) test_dying_kill(&g_wbd_thread);
            TEST_YIELD_UNTIL(test_dying_done(&g_wbd_thread));
            test_dying_reap(&g_wbd_thread);
        }
        u32 seen1 = g_twrite_seen;
        int pcc   = g_wbf_peer ? d9_close(g_wbf_peer) : 0;
        int fcc   = i == WBF_CLOSE ? spoor_clunk_rc(f) : d9_close(f);
        m23_end(root);

        TEST_ASSERT(started, "a thread a death can reach");
        TEST_EXPECT_EQ(slept, want[i].all ? 2ull : 1ull, want[i].what);
        TEST_ASSERT(early == !want[i].all, "it waits for each flush it owes, and for no other");
        TEST_EXPECT_EQ((u64)seen0, 0ull, "with nothing sent beside one");
        TEST_EXPECT_EQ((u64)locks, 0ull, "no Tlock either");
        TEST_ASSERT(done, "then it ends");
        TEST_EXPECT_EQ((u64)g_wbf_rc, want[i].sent ? 256ull : 0ull, "well");
        // The run that began meanwhile is a write beside the fstat: its bytes are not in the
        // size, or they would stand there with a time from before them.
        if (i == WBF_FSTAT) TEST_EXPECT_EQ(g_wbf_size, 0x100ull, "the size is the server's own");
        TEST_EXPECT_EQ((u64)seen1, (u64)want[i].sent, "a write goes to the server itself");
        TEST_EXPECT_EQ((u64)(s64)pcc, 0ull, "the other open closes");
        TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the close loses nothing");
    }
}

// A caught note ends the wait: the call answers EINTR and has applied nothing, and the
// run stays held. (An fstat from a program is no call that a note interrupts, native_note_class
// and vivarium_intr_class: its row shows the leg alone.)
void test_dev9p_wb_flush_wait_ends_for_a_caught_note(void) {
    static const enum wbf_call calls[] = { WBF_FSYNC, WBF_APPEND, WBF_FSTAT, WBF_PEER_TAKE };
    for (u32 i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        struct Spoor *root = NULL;
        struct Spoor *f = wbf_begin(&root, calls[i] == WBF_PEER_TAKE);
        TEST_ASSERT(f != NULL, "a held run, and a flush of it in the air");
        struct dev9p_priv *fp = dev9p_priv_of(f);
        u32 tl = g_tlock_seen;
        struct Proc *p = test_caught_proc(/*linux_pheno=*/true);
        struct test_caught_leg leg = test_caught_run(p, wbf_noted, NULL, wbf_peer_ends,
                                                     WBF_ARG(calls[i]), false);
        u32 len  = fp->wb_len;
        u32 seen = g_twrite_seen + (g_tlock_seen - tl);
        wbf_peer_ends(NULL);
        if (p) test_caught_proc_free(p, &leg);
        TEST_ASSERT(!leg.stranded, "the call came back");
        if (g_wbf_peer) (void)d9_close(g_wbf_peer);
        int  fcc   = d9_close(f);
        u64  total = g_twrite_total;
        bool pat   = g_twrite_pat_ok;
        if (g_wbf_peer) m23_end(root);
        else            wb_test_end(root);

        TEST_ASSERT(p != NULL, "a Linux Proc");
        TEST_ASSERT(leg.parked, "the call waits for the flush");
        TEST_ASSERT(leg.posted && leg.on_post, "the note ends the wait");
        TEST_EXPECT_EQ((u64)leg.rc, (u64)(s64)-T_E_INTR, "with EINTR");
        TEST_EXPECT_EQ((u64)len, 256ull, "the run is held as it was");
        TEST_EXPECT_EQ((u64)seen, 0ull, "and nothing was sent");
        TEST_EXPECT_EQ((u64)(s64)fcc, 0ull, "the close loses nothing");
        TEST_EXPECT_EQ(total, 256ull, "and lands the run alone");
        TEST_ASSERT(pat, "as written");
    }
}

void test_dev9p_lock_close_releases(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    lock_close_releases_body(root);
    larder_destroy(&fx_client()->larder);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);
}

void test_dev9p_cached_open_loose_wstat(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    cached_open_loose_wstat_body(root);
    cached_open_loose_wstat_authority_body(root);
    lock_wire_reset();
    larder_destroy(&fx_client()->larder);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);
}

// A loose cached open owns no fid until it needs one: its fsync binds the one
// its fstat and wstat would (vote M22). A name that no longer reaches the file
// leaves the file to sync all the same, as POSIX fsync does: the Tfsync goes on
// the start the open kept (Stratum's Tfsync commits the whole pool).
void test_dev9p_cached_open_loose_fsync(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 9 + 2);
    struct Spoor *co = co_loose_mint(root, data, (u32)sizeof(data), 0x77);
    TEST_ASSERT(co != NULL, "a loose cached open");
    struct dev9p_priv *cp = dev9p_priv_of(co);
    TEST_ASSERT(cp != NULL && cp->co_kfid == P9_NOFID, "with no fid bound");
    lock_wire_reset();
    g_ga_gen = 0x77;
    g_tfsync_seen = 0; g_tfsync_fid = P9_NOFID;
    g_wga_lerror_ecode = T_E_NOENT;
    s64 gone = (s64)dev9p.fsync(co, 0);
    u32 gone_seen = g_tfsync_seen, gone_fid = g_tfsync_fid, unasked = g_wga_lerror_ecode;
    g_wga_lerror_ecode = 0;
    s64 back = (s64)dev9p.fsync(co, 0);
    u32 kfid = cp->co_kfid, back_seen = g_tfsync_seen, back_fid = g_tfsync_fid;
    spoor_clunk(co);                 // fixture hygiene, before any assert
    (void)p9_client_reader_pump_ready(fx_client());
    lock_wire_reset();
    larder_destroy(&fx_client()->larder);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);

    TEST_EXPECT_EQ(gone, 0ll, "fsync when the name is gone");
    TEST_EXPECT_EQ((u64)unasked, 0ull, "the walk that found it gone was asked");
    TEST_EXPECT_EQ((u64)gone_seen, 1ull, "and one Tfsync");
    TEST_EXPECT_EQ((u64)gone_fid, 0ull, "on the start the open kept");
    TEST_EXPECT_EQ(back, 0ll, "fsync when it resolves");
    TEST_ASSERT(kfid != P9_NOFID, "binds");
    TEST_EXPECT_EQ((u64)back_seen, 2ull, "and sends a second Tfsync");
    TEST_EXPECT_EQ((u64)back_fid, (u64)kfid, "on that fid");
}

// SYS_FSYNC's gate (vote M22): either right reaches the Dev, as POSIX fsync
// works on a descriptor opened only for reading; a handle with neither answers
// EBADF with nothing sent, one variable from a leg that reaches the server. A
// navigation (CWALKONLY) handle syncs (vote M22a): corvus's rename-swap barrier
// syncs its directories through one.
void test_dev9p_fsync_rights(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    static const rights_t rts[4] = {
        RIGHT_READ, RIGHT_WRITE, RIGHT_TRANSFER, RIGHT_READ | RIGHT_WRITE,
    };
    hidx_t fd[4];
    for (int i = 0; i < 4; i++) {
        spoor_ref(root);                        // each slot consumes a reference
        fd[i] = handle_alloc(p, KOBJ_SPOOR, rts[i], root);
        TEST_ASSERT(fd[i] >= 0, "handle_alloc");
    }
    g_tfsync_seen = 0; g_tfsync_fid = P9_NOFID;
    s64 ro = sys_fsync_for_proc(p, fd[0], 0);
    u32 ro_seen = g_tfsync_seen, ro_fid = g_tfsync_fid;
    s64 wo = sys_fsync_for_proc(p, fd[1], 1);
    u32 wo_seen = g_tfsync_seen;
    s64 none = sys_fsync_for_proc(p, fd[2], 0);
    u32 none_seen = g_tfsync_seen;
    root->flag |= CWALKONLY;
    s64 nav = sys_fsync_for_proc(p, fd[3], 0);
    u32 nav_seen = g_tfsync_seen, nav_fid = g_tfsync_fid;
    root->flag &= ~CWALKONLY;
    // The fixtures go back before any assert: a red leg leaves none behind.
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);

    TEST_EXPECT_EQ(ro, 0ll, "a read-only handle syncs");
    TEST_EXPECT_EQ((u64)ro_seen, 1ull, "with one Tfsync");
    TEST_EXPECT_EQ((u64)ro_fid, 0ull, "on the root's fid");
    TEST_EXPECT_EQ(wo, 0ll, "a write-only handle syncs");
    TEST_EXPECT_EQ((u64)wo_seen, 2ull, "with a second");
    TEST_EXPECT_EQ(none, -(s64)T_E_BADF, "a handle with neither right: EBADF");
    TEST_EXPECT_EQ((u64)none_seen, 2ull, "and nothing sent");
    TEST_EXPECT_EQ(nav, 0ll, "a navigation handle, born R|W, syncs");
    TEST_EXPECT_EQ((u64)nav_seen, 3ull, "with a third Tfsync");
    TEST_EXPECT_EQ((u64)nav_fid, 0ull, "on its walked fid");
}

// A dead file's fid shares its inode number with the next file created, so a
// lock fid and a descriptor are the same file only if their generations agree
// once both have learned them. dev9p asks the server once per Spoor.
static void lock_ident_body(struct Spoor *f) {
    struct dev9p_priv *fp = dev9p_priv_of(f);
    TEST_ASSERT(fp != NULL && fp->lock_ident == DEV9P_IDENT_UNKNOWN,
                "an open file that has not learned its generation");
    lock_wire_reset();
    g_ga_valid = P9_GETATTR_BASIC | P9_GETATTR_GEN;
    g_ga_gen   = 0x1234567890ull;
    TEST_EXPECT_EQ((s64)dev9p.lock_ident(f), 0ll, "lock_ident");
    TEST_EXPECT_EQ(g_tgetattr_seen, 1u, "asks with one Tgetattr");
    TEST_ASSERT((g_tgetattr_mask & P9_GETATTR_GEN) != 0, "for the generation");
    TEST_ASSERT(fp->lock_ident == DEV9P_IDENT_GEN && fp->lock_gen == 0x1234567890ull,
                "and keeps it");
    TEST_EXPECT_EQ((s64)dev9p.lock_ident(f), 0ll, "again");
    TEST_EXPECT_EQ(g_tgetattr_seen, 1u, "without asking again");

    int err = 0;
    struct Spoor *o = dev9p.lock_owner(f, &err);
    TEST_ASSERT(o != NULL, "an owner");
    struct dev9p_priv *op = dev9p_priv_of(o);
    bool inherits = op && op->lock_ident == DEV9P_IDENT_GEN && op->lock_gen == fp->lock_gen;
    bool same = dev9p.lock_same_file(f, o);
    u64 g = op ? op->lock_gen : 0;
    if (op) op->lock_gen = g + 1;          // the file that took a dead one's number
    bool other_gen = dev9p.lock_same_file(f, o);
    if (op) op->lock_ident = DEV9P_IDENT_UNKNOWN;
    bool unknown_side = dev9p.lock_same_file(f, o);
    if (op) { op->lock_ident = DEV9P_IDENT_GEN; op->lock_gen = g; }
    lk_close(o);
    TEST_ASSERT(inherits, "the owner inherits its source's generation");
    TEST_ASSERT(same, "same number, same generation: the same file");
    TEST_ASSERT(!other_gen, "same number, another generation: another file");
    TEST_ASSERT(unknown_side, "a side that has not learned it matches by number");
}

// A dead file's fid answers ESTALE and learns nothing; a server that reports
// no generation leaves identity to the number.
static void lock_ident_refusals_body(struct Spoor *f) {
    struct dev9p_priv *fp = dev9p_priv_of(f);
    TEST_ASSERT(fp != NULL, "priv");
    lock_wire_reset();
    g_ga_fail_ecode = T_E_STALE;
    int rc = dev9p.lock_ident(f);
    g_ga_fail_ecode = 0;
    TEST_EXPECT_EQ((s64)rc, (s64)-T_E_STALE, "a dead file's fid: ESTALE");
    TEST_ASSERT(fp->lock_ident == DEV9P_IDENT_UNKNOWN, "and nothing learned");
    g_ga_valid = P9_GETATTR_BASIC;
    TEST_EXPECT_EQ((s64)dev9p.lock_ident(f), 0ll, "a server without generations");
    TEST_ASSERT(fp->lock_ident == DEV9P_IDENT_NONE, "is recorded as such");
    TEST_EXPECT_EQ(g_tgetattr_seen, 2u, "one question each");
    TEST_EXPECT_EQ((s64)dev9p.lock_ident(f), 0ll, "and not asked again");
    TEST_EXPECT_EQ(g_tgetattr_seen, 2u, "no third question");
}

void test_dev9p_lock_ident_generation(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct Spoor *f = lk_open_file(root);
    struct Spoor *g = f ? lk_open_file(root) : NULL;
    if (f && g) {
        lock_ident_body(f);
        lock_ident_refusals_body(g);
    } else {
        test_fail("open fileA twice");
    }
    g_ga_valid = 0x7ffu;
    g_ga_fail_ecode = 0;
    lock_wire_reset();
    if (g) lk_close(g);
    if (f) lk_close(f);
    teardown(root);
}

// Vote M31: a walk that asks the leaf's generation names the fid's file by it, so
// the file locks ask nothing more. The control, one variable away (the answer
// carries no generation): the name stays unknown, and the file locks ask, once.
void test_dev9p_m31_walk_names_the_file(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    const char *names[1] = { "fileA" };
    size_t lens[1] = { 5 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    u8  ident[2] = { 0xff, 0xff };
    u64 gen[2]   = { 0, 0 };
    u32 asked[2] = { 9, 9 };
    bool bound[2] = { false, false };
    for (u32 i = 0; i < 2; i++) {
        lock_wire_reset();
        g_wga_no_gen = i == 1;
        g_ga_gen     = 0x4242u;
        g_ga_valid   = P9_GETATTR_BASIC | P9_GETATTR_GEN;
        struct Spoor *nc = spoor_clone(root);
        struct Walkqid *w = nc ? dev9p.walk_attrs(root, nc, names, lens, 1, sts) : NULL;
        if (w == DEV_WALK_ATTRS_UNSUPPORTED) w = NULL;
        bound[i] = w && w->nqid == 1 && w->spoor == nc;
        if (w) walkqid_free(w);
        if (!bound[i]) {
            if (nc) { nc->aux = NULL; spoor_unref(nc); }
            continue;
        }
        struct dev9p_priv *np = dev9p_priv_of(nc);
        ident[i] = __atomic_load_n(&np->lock_ident, __ATOMIC_ACQUIRE);
        gen[i]   = __atomic_load_n(&np->lock_gen, __ATOMIC_RELAXED);
        u32 g0 = g_tgetattr_seen;
        (void)dev9p.lock_ident(nc);
        asked[i] = g_tgetattr_seen - g0;
        lk_drop(nc);
    }
    g_ga_valid = 0x7ffu;
    lock_wire_reset();
    teardown(root);

    TEST_ASSERT(bound[0] && bound[1], "two walks bind the leaf");
    TEST_EXPECT_EQ((u64)ident[0], (u64)DEV9P_IDENT_GEN, "a walk answered with the generation names the file by it");
    TEST_EXPECT_EQ(gen[0], 0x4242ull, "the leaf's");
    TEST_EXPECT_EQ((u64)asked[0], 0ull, "and the file locks ask nothing more");
    TEST_EXPECT_EQ((u64)ident[1], (u64)DEV9P_IDENT_UNKNOWN, "CONTROL: no generation in the answer: unknown");
    TEST_EXPECT_EQ((u64)asked[1], 1ull, "CONTROL: so the file locks ask, once");
}

// A strict cached open keeps its walk's fid (operator vote 20), so it locks
// like any open: a take and a test go on the kept fid, which the walk taught
// its generation, and the Proc owner is a zero-name clone of it. Before a take
// (Dev.lock_sync) its reads leave the snapshot for a clone of the kept
// fid opened for reading, installed once; a failure installs nothing and the
// snapshot still serves. The close clunks both fids.
void test_dev9p_cached_open_lock(void) {
    struct Spoor *root = make_open_client_and_root();
    struct larder *l = &fx_client()->larder;
    const char *names[1] = { "fileA" };
    size_t lens[1] = { 5 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 11 + 7);
    co_prime(root, "fileA", 5);
    larder_page_install(l, larder_gen_snapshot(l), 0x20, 0, 0, data, (u32)sizeof(data));
    lock_wire_reset();
    g_ga_gen = 0x77;
    struct Spoor *co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    TEST_ASSERT(co != NULL, "a cached open");
    struct dev9p_priv *cp = dev9p_priv_of(co);
    TEST_ASSERT(cp != NULL && cp->cached_open && cp->fid != P9_NOFID, "it keeps a fid");
    u32 kept = cp->fid;
    TEST_EXPECT_EQ((u64)__atomic_load_n(&cp->lock_ident, __ATOMIC_ACQUIRE),
                   (u64)DEV9P_IDENT_GEN, "its walk taught it the generation");
    TEST_EXPECT_EQ(__atomic_load_n(&cp->lock_gen, __ATOMIC_RELAXED), 0x77ull, "the file's");
    u32 ga0 = g_tgetattr_seen;
    TEST_EXPECT_EQ((s64)dev9p.lock_ident(co), 0ll, "lock_ident");
    TEST_EXPECT_EQ(g_tgetattr_seen, ga0, "asks nothing");

    struct t_file_lock ans = { 0 };
    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_RD, 0, 0, &ans), 0ll, "a test");
    TEST_EXPECT_EQ((u64)g_tgetlock_fid, (u64)kept, "goes on the kept fid");
    TEST_EXPECT_EQ((u64)cp->co_rfid, (u64)P9_NOFID, "and leaves the snapshot serving");

    u32 lo0 = g_lopen_seen;
    TEST_EXPECT_EQ((s64)dev9p.lock_sync(co), 0ll, "ACQUIRE");
    TEST_EXPECT_EQ(g_twalk_clone_seen, 1u, "clones");
    TEST_EXPECT_EQ((u64)g_twalk_clone_fid, (u64)kept, "the kept fid");
    TEST_EXPECT_EQ(g_lopen_seen, lo0 + 1u, "and opens the clone");
    TEST_EXPECT_EQ((u64)g_tlopen_fid, (u64)g_twalk_clone_newfid, "the clone, not the kept fid");
    TEST_EXPECT_EQ((u64)cp->co_rfid, (u64)g_twalk_clone_newfid, "installed as the read fid");
    u32 rf = cp->co_rfid;
    TEST_EXPECT_EQ((s64)dev9p.lock_sync(co), 0ll, "a second ACQUIRE");
    TEST_EXPECT_EQ(g_twalk_clone_seen, 1u, "asks nothing");

    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_RD, 0, 0, NULL), 0ll, "a take");
    TEST_EXPECT_EQ((u64)g_tlock_fid, (u64)kept, "goes on the kept fid");
    u8 buf[16];
    long r = dev9p.read(co, buf, (long)sizeof(buf), 0);
    TEST_EXPECT_EQ((s64)r, 5ll, "a read after the grant reaches the server");
    TEST_ASSERT(r == 5 && buf[0] == 'h' && buf[4] == 'o', "the server's bytes, not the snapshot's");
    TEST_EXPECT_EQ((u64)g_tread_fid, (u64)rf, "through the read fid");
    struct t_stat st;
    ga0 = g_tgetattr_seen;
    TEST_EXPECT_EQ((s64)dev9p.stat_native(co, &st), 0ll, "fstat after the grant");
    TEST_EXPECT_EQ(g_tgetattr_seen, ga0 + 1u, "asks the server");
    TEST_EXPECT_EQ(st.size, 0x100ull, "and answers its size");

    int err = 0;
    struct Spoor *o = dev9p.lock_owner(co, &err);
    TEST_ASSERT(o != NULL, "the Proc owner is minted");
    TEST_EXPECT_EQ((u64)g_twalk_clone_fid, (u64)kept, "as a clone of the kept fid");
    if (o) lk_close(o);

    g_clunk_seen = 0; g_clunk_fid_n = 0;
    spoor_clunk(co);
    TEST_EXPECT_EQ((u64)g_clunk_seen, 2ull, "the close clunks two fids");
    TEST_ASSERT((g_clunk_fids[0] == rf && g_clunk_fids[1] == kept) ||
                (g_clunk_fids[0] == kept && g_clunk_fids[1] == rf),
                "the read fid and the kept fid");
    (void)p9_client_reader_pump_ready(fx_client());

    // A failed ACQUIRE installs nothing: the clone goes back, and the snapshot
    // still serves.
    co_prime(root, "fileA", 5);
    larder_page_install(l, larder_gen_snapshot(l), 0x20, 0, 0, data, (u32)sizeof(data));
    co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    TEST_ASSERT(co != NULL, "a second cached open");
    cp = dev9p_priv_of(co);
    lock_wire_reset();
    g_tlopen_fail_ecode = 13;   // EACCES
    g_clunk_seen = 0; g_clunk_fid_n = 0;
    TEST_EXPECT_EQ((s64)dev9p.lock_sync(co), (s64)-T_E_NOLCK,
                   "an ACQUIRE the server refuses answers ENOLCK");
    TEST_EXPECT_EQ((u64)cp->co_rfid, (u64)P9_NOFID, "installs nothing");
    TEST_EXPECT_EQ((u64)g_clunk_seen, 1ull, "the clone goes back");
    TEST_EXPECT_EQ((u64)g_clunk_fids[0], (u64)g_twalk_clone_newfid, "that clone");
    (void)p9_client_reader_pump_ready(fx_client());
    r = dev9p.read(co, buf, (long)sizeof(buf), 0);
    TEST_ASSERT(r == 16 && buf[0] == data[0] && buf[15] == data[15], "the snapshot still serves");
    spoor_clunk(co);
    (void)p9_client_reader_pump_ready(fx_client());

    lock_wire_reset();
    larder_destroy(l);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);
}

// A fid as a peer's install would leave it: bound on the session, so a request
// naming it reaches the wire and the close that clunks it is answered.
static u32 co_peer_fid(void) {
    u32 fid = P9_NOFID;
    u16 nwqid = 0;
    struct p9_qid qids[1];
    if (p9_client_walk(fx_client(), /*root_fid=*/0, &fid, 0, NULL, NULL, &nwqid, qids) != 0)
        return P9_NOFID;
    return fid;
}

// Two threads can reach a cached open's first need together. The one that
// installs second gives its own fid back and uses the fid installed: none leaks,
// and none is replaced under a reader or a lock.
void test_dev9p_cached_open_install_race(void) {
    struct Spoor *root = make_open_client_and_root();
    struct larder *l = &fx_client()->larder;
    const char *names[1] = { "fileA" };
    size_t lens[1] = { 5 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 7 + 3);
    co_prime(root, "fileA", 5);
    larder_page_install(l, larder_gen_snapshot(l), 0x20, 0, 0, data, (u32)sizeof(data));
    lock_wire_reset();
    struct Spoor *co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    TEST_ASSERT(co != NULL, "a cached open");
    struct dev9p_priv *cp = dev9p_priv_of(co);
    TEST_ASSERT(cp != NULL, "priv");

    const u32 peer_r = co_peer_fid();
    TEST_ASSERT(peer_r != P9_NOFID, "a peer's read fid");
    g_race_rfid_priv = cp; g_race_fid = peer_r;
    g_clunk_seen = 0; g_clunk_fid_n = 0;
    TEST_EXPECT_EQ((s64)dev9p.lock_sync(co), 0ll,
                   "an ACQUIRE a peer's read fid beat");
    TEST_EXPECT_EQ((u64)cp->co_rfid, (u64)peer_r, "keeps the peer's");
    TEST_EXPECT_EQ((u64)g_clunk_seen, 1ull, "and gives its own back");
    TEST_EXPECT_EQ((u64)g_clunk_fids[0], (u64)g_twalk_clone_newfid, "the clone it opened");
    spoor_clunk(co);
    (void)p9_client_reader_pump_ready(fx_client());

    co = co_loose_mint(root, data, (u32)sizeof(data), 0x77);
    TEST_ASSERT(co != NULL, "a loose cached open");
    cp = dev9p_priv_of(co);
    TEST_ASSERT(cp != NULL, "its priv");
    lock_wire_reset();
    g_ga_gen = 0x77;
    const u32 peer_k = co_peer_fid();
    TEST_ASSERT(peer_k != P9_NOFID, "a peer's kept fid");
    g_race_kfid_priv = cp; g_race_fid = peer_k;
    g_clunk_seen = 0; g_clunk_fid_n = 0;
    TEST_EXPECT_EQ((s64)dev9p.lock(co, SYS_FILE_LOCK_RD, 0, 0, NULL), 0ll,
                   "a take a peer's bind beat");
    TEST_EXPECT_EQ((u64)cp->co_kfid, (u64)peer_k, "keeps the peer's fid");
    TEST_EXPECT_EQ((u64)g_clunk_seen, 1ull, "gives its own back");
    TEST_EXPECT_EQ((u64)g_clunk_fids[0], (u64)g_wga_newfid, "the one its walk bound");
    TEST_EXPECT_EQ((u64)g_tlock_fid, (u64)peer_k, "and locks on the peer's");
    spoor_clunk(co);
    (void)p9_client_reader_pump_ready(fx_client());

    g_race_rfid_priv = NULL;
    g_race_kfid_priv = NULL;
    lock_wire_reset();
    larder_destroy(l);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);
}

// A Loom ring's ops go straight to the server: registering a cached open
// installs its read fid, and the ring addresses that fid -- never P9_NOFID,
// never the unopened kept fid. A loose cached open binds its fid first, and a
// file it can no longer reach cannot be registered.
void test_dev9p_cached_open_loom(void) {
    struct Spoor *root = make_open_client_and_root();
    struct larder *l = &fx_client()->larder;
    const char *names[1] = { "fileA" };
    size_t lens[1] = { 5 };
    struct t_stat sts[DEV_WALK_ATTRS_MAX];
    static u8 data[0x200];
    for (u32 i = 0; i < sizeof(data); i++) data[i] = (u8)(i * 13 + 5);
    co_prime(root, "fileA", 5);
    larder_page_install(l, larder_gen_snapshot(l), 0x20, 0, 0, data, (u32)sizeof(data));
    lock_wire_reset();
    struct Spoor *co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    TEST_ASSERT(co != NULL, "a cached open");
    struct dev9p_priv *cp = dev9p_priv_of(co);
    u32 kept = cp ? cp->fid : P9_NOFID;
    struct p9_client *cl = NULL;
    u32 fid = 0;
    TEST_EXPECT_EQ((s64)dev9p_client_fid(co, &cl, &fid), 0ll, "client_fid");
    TEST_EXPECT_EQ((u64)fid, (u64)P9_NOFID, "an unregistered cached open offers a ring no fid");
    TEST_EXPECT_EQ((s64)dev9p_loom_register(co), 0ll, "registration");
    TEST_ASSERT(cp->co_rfid != P9_NOFID && cp->co_rfid != kept, "installs a read fid");
    TEST_EXPECT_EQ((u64)g_tlopen_fid, (u64)cp->co_rfid, "opened for reading");
    TEST_EXPECT_EQ((s64)dev9p_client_fid(co, &cl, &fid), 0ll, "client_fid");
    TEST_EXPECT_EQ((u64)fid, (u64)cp->co_rfid, "the ring's ops address it");
    TEST_ASSERT(cl == fx_client(), "on the open's client");
    spoor_clunk(co);
    (void)p9_client_reader_pump_ready(fx_client());

    larder_page_install(l, larder_gen_snapshot(l), 0x20, 0, 0, data, (u32)sizeof(data));
    fx_client()->loose = true;
    co = dev9p.open_cached(root, (const char *const *)names, lens, 1, sts);
    fx_client()->loose = false;
    TEST_ASSERT(co != NULL, "a loose cached open");
    cp = dev9p_priv_of(co);
    TEST_ASSERT(cp != NULL && cp->fid == P9_NOFID, "keeps no fid");
    g_wga_lerror_ecode = T_E_NOENT;
    TEST_EXPECT_EQ((s64)dev9p_loom_register(co), (s64)-T_E_STALE,
                   "a name that is gone cannot be registered");
    TEST_EXPECT_EQ((u64)cp->co_rfid, (u64)P9_NOFID, "and installs nothing");
    TEST_EXPECT_EQ((s64)dev9p_loom_register(co), 0ll, "a name that resolves can");
    TEST_ASSERT(cp->co_kfid != P9_NOFID, "it binds");
    TEST_ASSERT(cp->co_rfid != P9_NOFID && cp->co_rfid != cp->co_kfid, "then installs a read fid");
    TEST_EXPECT_EQ((s64)dev9p_client_fid(co, &cl, &fid), 0ll, "client_fid");
    TEST_EXPECT_EQ((u64)fid, (u64)cp->co_rfid, "the ring's ops address it");
    spoor_clunk(co);
    (void)p9_client_reader_pump_ready(fx_client());

    lock_wire_reset();
    larder_destroy(l);
    __atomic_store_n(&fx_client()->cacheable, false, __ATOMIC_RELAXED);
    teardown(root);
}

// ER-2: what the server said about a walk reaches the caller, by value. Both wire ops.
void test_dev9p_walk_reports_the_reason(void) {
    static const struct { u32 ecode; int want; const char *what; } cases[] = {
        { 5,    T_E_IO,    "Rlerror(EIO) reads EIO" },
        { 2,    T_E_NOENT, "Rlerror(ENOENT) is a miss" },
        { 116,  116,       "Rlerror(ESTALE) crosses, by value" },
        { 13,   T_E_ACCES, "Rlerror(EACCES) crosses" },
        { 1,    T_E_IO,    "Rlerror(EPERM) is -1 here, which never reads as errno 1" },
        { 5000, T_E_IO,    "an ecode out of range reads EIO" },
    };
    const char  *name = "etc";
    const char  *names[1] = { "etc" };
    const size_t lens[1]  = { 3 };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct Spoor *root = make_open_client_and_root();
        TEST_ASSERT(root != NULL, "client + root");

        struct Spoor *nc = spoor_clone(root);
        TEST_ASSERT(nc != NULL, "clone");
        g_walk_lerror_ecode = cases[i].ecode;
        int why = -1;
        struct Walkqid *w = dev_walk(root, nc, &name, 1, &why);
        bool walk_failed = w == NULL;
        if (w) { walkqid_free(w); spoor_clunk(nc); } else { nc->aux = NULL; spoor_unref(nc); }

        struct Spoor *nf = spoor_clone(root);
        TEST_ASSERT(nf != NULL, "clone");
        struct t_stat sts[1];
        g_wga_lerror_ecode = cases[i].ecode;
        int fwhy = -1;
        struct Walkqid *fw = dev_walk_attrs(root, nf, names, lens, 1, sts, &fwhy);
        bool fused_failed = fw == NULL;
        if (fw) { walkqid_free(fw); spoor_clunk(nf); } else { nf->aux = NULL; spoor_unref(nf); }

        struct Spoor *ok = spoor_clone(root);
        TEST_ASSERT(ok != NULL, "clone");
        int owhy = -1;
        struct Walkqid *owalk = dev_walk(root, ok, &name, 1, &owhy);
        bool control = owalk != NULL;
        if (owalk) { walkqid_free(owalk); spoor_clunk(ok); }
        else       { ok->aux = NULL; spoor_unref(ok); }
        teardown(root);

        TEST_ASSERT(walk_failed, cases[i].what);
        TEST_EXPECT_EQ(why, cases[i].want, cases[i].what);
        TEST_ASSERT(fused_failed, cases[i].what);
        TEST_EXPECT_EQ(fwhy, cases[i].want, cases[i].what);
        TEST_ASSERT(control, "control: the next walk goes through");
        TEST_EXPECT_EQ(owhy, 0, "control: and has no reason");
    }
}

// A server's ENOSYS to the base op is no missing translator. The fused op's ENOSYS is
// its latch, so only the plain walk meets this.
void test_dev9p_walk_enosys_reads_eio(void) {
    static const u32 ecodes[] = { 38, 95 };
    const char *name = "etc";
    for (unsigned i = 0; i < sizeof ecodes / sizeof ecodes[0]; i++) {
        struct Spoor *root = make_open_client_and_root();
        TEST_ASSERT(root != NULL, "client + root");
        struct Spoor *nc = spoor_clone(root);
        TEST_ASSERT(nc != NULL, "clone");
        g_walk_lerror_ecode = ecodes[i];
        int why = -1;
        struct Walkqid *w = dev_walk(root, nc, &name, 1, &why);
        bool failed = w == NULL;
        if (w) { walkqid_free(w); spoor_clunk(nc); } else { nc->aux = NULL; spoor_unref(nc); }
        // The clone walk, nname 0, has its own arm.
        struct Spoor *nc0 = spoor_clone(root);
        if (!nc0) { teardown(root); TEST_ASSERT(false, "clone"); }
        g_walk_lerror_ecode = ecodes[i];
        int why0 = -1;
        struct Walkqid *w0 = dev_walk(root, nc0, NULL, 0, &why0);
        bool failed0 = w0 == NULL;
        if (w0) { walkqid_free(w0); spoor_clunk(nc0); } else { nc0->aux = NULL; spoor_unref(nc0); }
        teardown(root);
        TEST_ASSERT(failed, "the walk failed");
        TEST_EXPECT_EQ(why, T_E_IO, "the server is broken: EIO");
        TEST_ASSERT(failed0, "the clone walk failed");
        TEST_EXPECT_EQ(why0, T_E_IO, "and it says EIO too");
    }
}

// SYS_WALK_CREATE's clone walk: a leaf Dev's NULL stays EIO, a server's reason crosses.
void test_dev9p_walk_create_clone_keeps_the_reason(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "client + root");
    hidx_t base = 0;
    struct Proc *p = oc9_proc(root, &base);
    if (!p) { teardown(root); TEST_ASSERT(false, "the fixture's Proc"); }
    g_walk_lerror_ecode = 28;
    s64 r = sys_walk_create_kname_for_proc(p, (u64)base, "capefile", 8, 1 /*OWRITE*/, 0644);
    g_walk_lerror_ecode = 0;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    teardown(root);
    TEST_EXPECT_EQ(r, (s64)-28, "the clone walk's ENOSPC is what create reports");
}

// Round 10 F2: an open with no name told a lost run through the record marks it
// told for nobody, since it may be a deleted file's (vote M35): a later open of the
// file, named by its generation, is told it still (votes M27, M30a). The control,
// one variable away (the reporting open named by the file's generation, which
// hears it as its own file's): the later open is told nothing.
void test_dev9p_m35_unnamed_report_marks_no_record_told(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 2; i++) {
        bool unnamed = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        struct Spoor *f1 = m31_create(root, true, 0x51u);
        struct Spoor *o = NULL;
        if (f1 && unnamed) {
            g_ga_fail_ecode = T_E_IO;
            o = m23_peer(root, 0 /*OREAD*/);
            g_ga_fail_ecode = 0;
        } else if (f1) {
            g_ga_valid = P9_GETATTR_BASIC | P9_GETATTR_GEN;
            g_ga_gen   = 0x51u;
            o = m23_peer(root, 0 /*OREAD*/);
            g_ga_valid = 0x7ffu;
        }
        struct dev9p_priv *op = o ? dev9p_priv_of(o) : NULL;
        u8 wb = op ? op->wb_name : 0xff;
        wb_wire_reset();
        long w0 = f1 ? dev9p.write(f1, chunk, 256, 0) : -1;
        g_twrite_fail_ecode = T_E_IO;
        int fo = o ? dev9p.fsync(o, 0) : 1;
        g_twrite_fail_ecode = 0;
        g_ga_valid = P9_GETATTR_BASIC | P9_GETATTR_GEN;
        g_ga_gen   = 0x51u;
        struct Spoor *later = o ? m23_peer(root, 0 /*OREAD*/) : NULL;
        g_ga_valid = 0x7ffu;
        struct dev9p_priv *lp = later ? dev9p_priv_of(later) : NULL;
        u8 lwb = lp ? lp->wb_name : 0xff;
        int fl = later ? dev9p.fsync(later, 0) : 1;
        int lc = later ? d9_close(later) : -1;
        int oc = o ? d9_close(o) : -1;
        int c1 = f1 ? d9_close(f1) : -1;
        m23_end(root);

        TEST_ASSERT(f1 != NULL && o != NULL && later != NULL, "a holder, a reporting open, a later open");
        TEST_EXPECT_EQ((u64)wb, unnamed ? (u64)DEV9P_WB_FAILED : (u64)DEV9P_WB_GEN,
                       "premise: the reporting open has no name, or (control) the file's");
        TEST_EXPECT_EQ((u64)lwb, (u64)DEV9P_WB_GEN, "premise: the later open is named by the generation");
        TEST_EXPECT_EQ((u64)w0, 256ull, "the holder's write is held");
        TEST_EXPECT_EQ((u64)(s64)fo, (u64)(s64)-T_E_IO, "the reporting open is told the refused run");
        if (unnamed)
            TEST_EXPECT_EQ((u64)(s64)fl, (u64)(s64)-T_E_IO,
                           "an unnamed report marks nothing: the later open is told it");
        else
            TEST_EXPECT_EQ((u64)(s64)fl, 0ull,
                           "CONTROL: the file's own open heard it: the later open is told nothing");
        TEST_ASSERT(lc == 0 && oc == 0, "the opens close");
        TEST_EXPECT_EQ((u64)(s64)c1, (u64)(s64)-T_E_IO, "the holder keeps its latch for its own close");
    }
}

// Round 10 F3: a leg by number takes at most WB_LEG_VISIT_MAX holders a look, then
// looks again from the first it has not passed: nine holders at one number, of nine
// generations, all land before an unnamed open's read. The control, one variable
// away (the reading open named by one of them): its leg lands that holder alone.
void test_dev9p_s15_leg_visits_past_its_batch(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 2; i++) {
        bool unnamed = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        struct Spoor *h[9] = {0};
        bool all = true;
        for (u32 k = 0; k < 9; k++) {
            h[k] = m31_create(root, true, 0x41u + k);
            struct dev9p_priv *hp = h[k] ? dev9p_priv_of(h[k]) : NULL;
            all = all && hp && hp->wb_eligible;
        }
        struct Spoor *o = NULL;
        if (all && unnamed) {
            g_ga_fail_ecode = T_E_IO;
            o = m23_peer(root, 0 /*OREAD*/);
            g_ga_fail_ecode = 0;
        } else if (all) {
            g_ga_valid = P9_GETATTR_BASIC | P9_GETATTR_GEN;
            g_ga_gen   = 0x45u;
            o = m23_peer(root, 0 /*OREAD*/);
            g_ga_valid = 0x7ffu;
        }
        wb_wire_reset();
        u32 held = 0;
        for (u32 k = 0; k < 9; k++)
            if (h[k] && dev9p.write(h[k], chunk, 256, 0) == 256) held++;
        u8 rb[16];
        long r = o ? dev9p.read(o, rb, sizeof(rb), 0) : -1;
        u32 seen = g_twrite_seen;
        u32 left = 0;
        for (u32 k = 0; k < 9; k++) {
            struct dev9p_priv *hp = h[k] ? dev9p_priv_of(h[k]) : NULL;
            left += hp ? hp->wb_len : 0;
        }
        int oc = o ? d9_close(o) : 0;
        int cc = 0;
        for (u32 k = 0; k < 9; k++)
            if (h[k] && d9_close(h[k]) != 0) cc++;
        m23_end(root);

        TEST_ASSERT(all, "premise: nine holders at one number, of nine generations");
        TEST_ASSERT(o != NULL, "a reading open");
        TEST_EXPECT_EQ((u64)held, 9ull, "every write is held");
        TEST_ASSERT(r >= 0, "the read answers");
        if (unnamed) {
            TEST_EXPECT_EQ((u64)seen, 9ull, "an unnamed open's leg lands all nine, past one look's eight");
            TEST_EXPECT_EQ((u64)left, 0ull, "nothing is left staged");
        } else {
            TEST_EXPECT_EQ((u64)seen, 1ull, "CONTROL: a named open's leg lands its own file's holder alone");
            TEST_EXPECT_EQ((u64)left, 8ull * 256ull, "CONTROL: the other eight stay staged");
        }
        TEST_ASSERT(oc == 0 && cc == 0, "all close");
    }
}

static struct test_dying g_s15_writer;
static struct Spoor     *g_s15_older;
static struct Spoor     *g_s15_newer;
static long              g_s15_wo;
static long              g_s15_wn;

static void s15_writes(void *arg) {
    u8 *chunk = (u8 *)arg;
    g_s15_wo = g_s15_older ? dev9p.write(g_s15_older, chunk, 256, 0) : -1;
    g_s15_wn = g_s15_newer ? dev9p.write(g_s15_newer, chunk + 256, 256, 0) : -1;
}

// Round 10 F3: a leg that meets a run on its way to a closer lands the holders it
// collected, waits, and looks again past the closer's entry: the holder registered
// after the closer's entry lands before the wait, the one registered before it once
// the closer is done. The control, one variable away (no closer entry): both land
// with no wait. A test entry with no holder stands for the closer job's.
void test_dev9p_s15_leg_resumes_after_a_closer(void) {
    u8 *chunk = m23_chunk();
    TEST_ASSERT(chunk != NULL, "scratch");
    for (u32 i = 0; i < 2; i++) {
        bool closer = i == 0;
        struct Spoor *root = m31_root();
        TEST_ASSERT(root != NULL, "root");
        // The reader opens before the closer's entry stands: the open's own leg
        // would wait it out, on this thread, with nothing to end the wait.
        g_ga_fail_ecode = T_E_IO;
        struct Spoor *o = m23_peer(root, 0 /*OREAD*/);
        g_ga_fail_ecode = 0;
        struct Spoor *older = m31_create(root, true, 0x52u);
        if (closer) dev9p_wb_test_job_gen(fx_client(), M23_PATH, 0x53u, true);
        struct Spoor *newer = older ? m31_create(root, true, 0x51u) : NULL;
        struct dev9p_priv *op = older ? dev9p_priv_of(older) : NULL;
        struct dev9p_priv *np = newer ? dev9p_priv_of(newer) : NULL;
        bool both = op && np && op->wb_eligible && np->wb_eligible;
        wb_wire_reset();
        // Every write's leg, the holder's own included, waits out a closer's
        // entry it matches, and only this thread ends the entry: the writes
        // run on a thread of their own, killed if they wait.
        g_s15_older = older;
        g_s15_newer = newer;
        g_s15_wo    = -1;
        g_s15_wn    = -1;
        bool wstarted = test_dying_start(&g_s15_writer, s15_writes, chunk, /*dead_now=*/false);
        bool wdone    = false;
        if (wstarted) {
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_s15_writer));
            wdone = test_dying_done(&g_s15_writer);
            if (!wdone) test_dying_kill(&g_s15_writer);
            TEST_YIELD_UNTIL(test_dying_done(&g_s15_writer));
            test_dying_reap(&g_s15_writer);
        }
        long wo = g_s15_wo;
        long wn = g_s15_wn;
        g_m23_spoor = o;
        g_m23_rc    = -1;
        bool started = both && o && test_dying_start(&g_m23_thread, m23_dying_read, NULL,
                                                     /*dead_now=*/false);
        bool early = false;
        u32 nleft_mid = 0xffffffffu, oleft_mid = 0xffffffffu;
        if (started && closer) {
            struct Rendez rz;
            rendez_init(&rz);
            (void)tsleep(&rz, m23_never, NULL, timer_now_ns() + 50000000ull);
            early     = test_dying_done(&g_m23_thread);
            nleft_mid = np->wb_len;
            oleft_mid = op->wb_len;
        }
        if (closer) dev9p_wb_test_job_gen(fx_client(), M23_PATH, 0x53u, false);
        bool done = false;
        if (started) {
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_m23_thread));
            done = test_dying_done(&g_m23_thread);
            if (!done) test_dying_kill(&g_m23_thread);
            TEST_YIELD_UNTIL(test_dying_done(&g_m23_thread));
            test_dying_reap(&g_m23_thread);
        }
        u32 seen  = g_twrite_seen;
        u32 oleft = op ? op->wb_len : 0xffffffffu;
        u32 nleft = np ? np->wb_len : 0xffffffffu;
        int oc = o ? d9_close(o) : -1;
        int cn = newer ? d9_close(newer) : -1;
        int co = older ? d9_close(older) : -1;
        m23_end(root);

        TEST_ASSERT(both, "premise: two holders at one number, of two generations");
        TEST_ASSERT(o != NULL && started, "an unnamed open reading on its own thread");
        TEST_ASSERT(wstarted && wdone, "the writes end: neither leg waits on the closer's entry");
        TEST_ASSERT(wo == 256 && wn == 256, "both writes are held");
        if (closer) {
            TEST_ASSERT(!early, "the read waits while the closer's entry stands");
            TEST_EXPECT_EQ((u64)nleft_mid, 0ull, "the newer holder landed before the wait");
            TEST_EXPECT_EQ((u64)oleft_mid, 256ull, "the older holder waits behind the closer's entry");
        }
        TEST_ASSERT(done, "the read ends");
        TEST_ASSERT(g_m23_rc >= 0, "and answers");
        TEST_EXPECT_EQ((u64)seen, 2ull, "both runs landed");
        TEST_EXPECT_EQ((u64)(oleft + nleft), 0ull, "nothing is left staged");
        TEST_ASSERT(oc == 0 && cn == 0 && co == 0, "all close");
    }
}

// Round 10 F4 (ARCH 8.8.3): a death during the plain walk's Tgetattr fails the walk,
// as a caught note does. The death abandons the Tgetattr with its reply unread and
// flushes it, so both arms run over the FIFO, where the Tflush goes out and the
// session lives. A dying thread sends no Tclunk: the fid it bound is handed on (the
// closer's in production; this bare client, with no attachment, counts a refusal,
// its line kept out of the log, where tools/test.sh reads it as a failed hand-off).
// The control, one variable away (the same refusal on a thread no death has
// reached): the walk succeeds unnamed.
static struct Spoor   *g_f3_root;
static struct Spoor   *g_f3_nc;
static struct Walkqid *g_f3_w;
static u16             g_f3_werr;
static struct test_dying g_f3_thread;
static bool              g_f3_die_on_ga;

static void f3_walk(void *arg) {
    (void)arg;
    struct Thread *t = current_thread();
    if (g_f3_die_on_ga) g_ga_kill_proc = t->proc;    // armed here: no race with the start
    t->walk_errno = 0;
    const char *names[1] = { "wbfile" };
    g_f3_w    = dev9p.walk(g_f3_root, g_f3_nc, names, 1);
    g_f3_werr = t->walk_errno;
    t->walk_errno = 0;
}

void test_dev9p_f3_plain_walk_death_fails_the_walk(void) {
    for (u32 i = 0; i < 2; i++) {
        bool dying = i == 0;
        struct Spoor *root = m31_root_on(true);
        TEST_ASSERT(root != NULL, "root");
        g_f3_root = root;
        g_f3_nc   = spoor_clone(root);
        g_f3_w    = NULL;
        g_f3_werr = 0;
        TEST_ASSERT(g_f3_nc != NULL, "a clone to walk into");
        g_twalk_path_ov = M23_PATH;
        g_ga_fail_ecode = T_E_IO;
        u32 cl0 = g_clunk_seen;
        u32 ga0 = g_tgetattr_seen;
        struct p9_closer_stats st0, st1;
        p9_closer_stats(&st0);
        bool started = true;
        if (dying) {
            // Killed as its Tgetattr is answered: a death pending before the walk
            // refuses the Twalk itself, and no Tgetattr is asked.
            g_f3_die_on_ga = true;
            p9_clunk_refused_quiet_for_test(true);
            started = test_dying_start(&g_f3_thread, f3_walk, NULL, /*dead_now=*/false);
            if (started) {
                TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_f3_thread));
                if (test_dying_done(&g_f3_thread)) test_dying_reap(&g_f3_thread);
            }
            p9_clunk_refused_quiet_for_test(false);
            g_f3_die_on_ga = false;
        } else {
            f3_walk(NULL);
        }
        p9_closer_stats(&st1);
        g_ga_kill_proc  = NULL;
        g_ga_fail_ecode = 0;
        g_twalk_path_ov = 0;
        u32 asked   = g_tgetattr_seen - ga0;
        u32 clunked = g_clunk_seen - cl0;
        u64 handed  = st1.live_refusals - st0.live_refusals;
        bool settled = !g_f3_thread.proc;        // a walker still running keeps its walk, fid and client
        bool bound = settled && g_f3_w && g_f3_w->nqid == 1;
        if (settled && g_f3_w) walkqid_free(g_f3_w);
        struct dev9p_priv *np = bound ? dev9p_priv_of(g_f3_nc) : NULL;
        u8 wb = np ? np->wb_name : 0xff;
        // What the server answered and nobody read, one frame a pump: the abandoned
        // Tgetattr's reply and the Rflush behind it.
        u32 drained = 0;
        for (u32 k = 0; settled && k < 8u; k++) {
            if (p9_client_reader_pump_ready(fx_client()) != P9_PUMP_PROGRESS) break;
            drained++;
        }
        bool alive = !fx_client()->dead;
        u32 cl1 = g_clunk_seen;
        if (settled) {
            if (bound) spoor_clunk(g_f3_nc);
            else { g_f3_nc->aux = NULL; spoor_unref(g_f3_nc); }
            if (g_clunk_seen != cl1) (void)p9_client_reader_pump_ready(fx_client());
            m23_end(root);
        }

        TEST_ASSERT(started, "the walking thread starts");
        TEST_EXPECT_EQ((u64)asked, 1ull, "premise: the plain walk asked its Tgetattr");
        if (dying) {
            TEST_ASSERT(!bound, "a death during it fails the walk");
            TEST_ASSERT(g_f3_werr != 0, "with a reason");
            TEST_EXPECT_EQ((u64)clunked, 0ull, "the dying thread sends no Tclunk");
            TEST_EXPECT_EQ(handed, 1ull, "it hands the fid on: a refusal on this bare client");
            TEST_EXPECT_EQ((u64)drained, 2ull, "the abandoned reply and the Rflush drain");
            TEST_ASSERT(alive, "and the session lives on");
        } else {
            TEST_ASSERT(bound, "CONTROL: no death: the refusal leaves the walk standing");
            TEST_EXPECT_EQ((u64)wb, (u64)DEV9P_WB_FAILED, "CONTROL: and the open has no name");
        }
    }
}

// A walk that names a new fid where the table may not grow for want of memory. It
// says ENOMEM, so that a union takes it for a shortage and no hole, in the plain walk
// and in the one that asks for the attributes. An op that names no new fid needs no
// memory, and with some to be had the walks answer too. A user's thread asks: the
// kernel's own have a reserve.
static struct { struct Spoor *root; int walk, many, stat; u16 n; volatile bool here, go; } g_nm;
static struct test_dying g_nm_thread;

static void nm_look(void *arg) {
    (void)arg;
    struct Spoor *root = g_nm.root, *nc = spoor_clone(root);
    struct t_stat st;
    if (!nc) return;
    __atomic_store_n(&g_nm.here, true, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_nm.go, __ATOMIC_ACQUIRE)) sched();
    struct Walkqid *w = dev_walk(root, nc, NULL, 0, &g_nm.walk);
    if (w) { walkqid_free(w); spoor_clunk(nc); }
    else   { nc->aux = NULL; spoor_unref(nc); }
    g_nm.stat = spoor_stat_native(root, &st);
    const u8 *name = (const u8 *)"x";
    const size_t len = 1;
    u32 new_fid = P9_NOFID;
    struct p9_qid qid;
    struct p9_attr attr;
    struct p9_client *c = fx_client();
    g_nm.many = p9_client_walkgetattr(c, ((struct dev9p_priv *)root->aux)->fid, &new_fid,
                                      P9_GETATTR_BASIC, 1, &name, &len, &g_nm.n, &qid, &attr);
    if (g_nm.many == 0 && g_nm.n == 1) (void)p9_client_clunk_async(c, new_fid);
}

void test_dev9p_no_memory_is_told(void) {
    struct Spoor *root = make_open_client_and_root();
    TEST_ASSERT(root != NULL, "root");
    struct p9_client *c = fx_client();
    p9_session_use_pool(&c->session, account_root(), NULL, 0);
    size_t used = p9_session_fill_fids_for_test(&c->session, P9_FID_CHUNK);
    int walk[2], many[2], stat[2];
    bool ran[2] = { false, false };
    for (u32 k = 0; k < 2; k++) {
        g_nm.root = root;
        g_nm.walk = g_nm.many = g_nm.stat = -1;
        g_nm.here = g_nm.go = false;
        if (!test_dying_start(&g_nm_thread, nm_look, NULL, /*dead_now=*/false)) break;
        // The pool is filled once the thread has what it needs to run.
        TEST_YIELD_UNTIL_SOFT(g_nm.here || test_dying_done(&g_nm_thread));
        (void)image_cache_evict_idle_for_test();
        const u32 park = k == 0 ? capacity_pool_pages() - capacity_pool_charged() : 0;
        if (park) capacity_pool_park_for_test(park);
        __atomic_store_n(&g_nm.go, true, __ATOMIC_RELEASE);
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_nm_thread));
        ran[k] = test_dying_done(&g_nm_thread);
        if (park) capacity_pool_unpark_for_test(park);
        if (!ran[k]) break;                     // it keeps the root and the client
        test_dying_reap(&g_nm_thread);
        walk[k] = g_nm.walk; many[k] = g_nm.many; stat[k] = g_nm.stat;
    }
    TEST_ASSERT(ran[0] && ran[1], "both threads ran");
    bool live = !c->dead;
    teardown(root);
    TEST_EXPECT_EQ(used, (size_t)P9_FID_CHUNK, "premise: the table's first chunk is full");
    TEST_EXPECT_EQ(walk[0], T_E_NOMEM, "a walk");
    TEST_EXPECT_EQ(many[0], -P9_E_NOMEM, "a walk that asks for the attributes");
    TEST_EXPECT_EQ(stat[0], 0, "an op that names no new fid needs no memory");
    TEST_ASSERT(walk[1] == 0 && many[1] == 0 && stat[1] == 0, "control: with memory each answers");
    TEST_ASSERT(live, "the session lives");
}
