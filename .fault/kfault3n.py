#!/usr/bin/env python3
"""kfault3.py TREE plant | restore | check | tests -- B-3k's kernel faults, all in ONE kernel.

Each fault is compiled in behind a switch (kf_on == N). In the planted kernel test_run_all runs no
suite: it runs each fault's test with the switch off (must pass), then with it on (must fail), and
every test once more with it off (must still pass: a fault that strands something would make the
reds after it worthless), prints one KF line each and ends the machine. One boot for all of them.
Two older faults strand a closer for good and keep a boot each: kfaults.sh place-held closer-owes-itself.
One more ends the machine (the kernel reads a kernel address for a program): kfaults.sh entry-not-checked-again.
And one leaves its thread behind: kfaults.sh refused-for-ever.
"""
import re, subprocess, sys

S, P, H, A, L, U, D, I, T = ("kernel/syscall.c", "kernel/poll.c", "kernel/handle.c", "kernel/9p_attach.c",
                             "kernel/loom.c", "mm/slub.c", "kernel/dev9p.c", "kernel/pipe.c", "kernel/test/test.c")
V, G, M, N = ("vivarium.a_vector_is_one_transfer", "vivarium.readv_writev_guard_iovec_array",
              "vivsock.recvmsg_scatters_one_datagram", "sys_prw.no_room_for_the_stage")
PL, VP, FM, FG = ("poll.long_call_is_paid_for", "vivarium.poll_translated_long_and_short",
                  "filelock.walk_meets_an_open_that_moves", "filelock.walk_goes_back_for_what_it_missed")
CG, CO, CW, CE, CN, CR = ("p9_closer.refused_op_gets_itself_a_closer",
                  "p9_closer.refused_op_outlasts_another_sessions_refusals",
                  "p9_closer.refused_op_waits_for_the_closes_before_it",
                  "p9_closer.refused_op_is_refused_in_the_end",
                  "p9_closer.refused_op_wait_ends_for_a_caught_note", "p9_closer.refused_ring_op_may_be_sent_again")
LO, LW, CP = "9p_client.loom_marked_offset", "9p_client.loom_weft_write_e2e", "capacity.kmalloc_user_is_the_pools"
DD, DM, DZ = "kernel/devdev.c", "dev9p.read_past_a_message_fills_pages", "devdev.made_up_bytes_are_stored"
SA, GW = "sys_prw.a_short_answer_goes_on", "sys_prw.a_long_call_gives_way"
PW, PS, DS = "pipe.a_long_write_is_whole", "pipe.write_short_when_partially_full", "dev9p.stored_is_a_plain_versioned_file"
ST, WS = "kernel/stalk.c", "stalk.walk_attrs_unknown_mount_split"
FAULTS = [   # file, test, name, old, new (# stands for the switch being on)
    (S, V, "every step starts the vector anew", "    u64 skip = u->skip, done = 0;\n", "    u64 skip = # ? 0 : u->skip, done = 0;\n"),
    (S, V, "an entry left behind counts for nothing", "{ skip -= e.len; continue; }", "{ skip -= # ? 0 : e.len; continue; }"),
    (S, V, "the entries' ranges are not judged first", "        if (!sys_validate_user_buf(e.base, e.len))   away", "        if (!# && !sys_validate_user_buf(e.base, e.len))   away"),
    (S, "waterhole.a_vector_is_one_transfer", "a bad range hides the sum behind it", "e.len))   away = true;", "e.len))   { if (#) return -(s64)T_E_FAULT; away = true; }"),
    (S, G, "the vector before the descriptor", "    if (positioned && off < 0)                       return -(s64)T_E_INVAL;\n    struct rw_file f;\n",
        "    if (positioned && off < 0)                       return -(s64)T_E_INVAL;\n    struct rw_file f;\n    if (#) {\n        u32 n0; u64 t0;\n"
        "        s64 r0 = sys_vector_check(vec_va, count, most, &n0, &t0);\n        if (r0 < 0) return r0;\n    }\n"),
    (S, G, "either right will do", 'sys_hidx_arg(fd), write ? RIGHT_WRITE : RIGHT_READ, &f))',
        'sys_hidx_arg(fd), # ? 0 : write ? RIGHT_WRITE : RIGHT_READ, &f))'),
    (S, G, "O_PATH moves nothing gladly", '    s64 rc = (f.c->flag & CWALKONLY) ? -(s64)T_E_BADF\n',
        '    s64 rc = (!# && (f.c->flag & CWALKONLY)) ? -(s64)T_E_BADF\n'),
    (S, M, "no byte more is asked for", "hdr + room + (dgram ? 1u : 0u)", "hdr + room + (dgram && !# ? 1u : 0u)"),
    (S, M, "one byte more of a stream too", "= hdr + room + (dgram", "= (# && !dgram ? 1u : 0u) + hdr + room + (dgram"),
    (S, M, "cut without a word", "        outflags = VIV_MSG_TRUNC;\n", "        outflags = # ? 0 : VIV_MSG_TRUNC;\n"),
    (S, M, "a page is the most, as it was", "    const u64  room  = (total < most) ? total : most;\n", "    const u64  room  = # && total > 4096 ? 4096 : (total < most) ? total : most;\n"),
    (S, M, "no room, no read", "    if (ask != 0) got = spoor_read_on(dsp, msg, ask,", "    if (ask != 0 && !(# && total == 0)) got = spoor_read_on(dsp, msg, ask,"),
    (S, M, "the last one asked is the sender", "        name_addr = ((u32)from[0] << 24)", "        if (#) name_port = e.remote_port;\n        else name_addr = ((u32)from[0] << 24)"),
    (S, M, "a stream has a sender", "    u16 name_port = dgram ? e.remote_port : 0; ", "    u16 name_port = dgram || # ? e.remote_port : 0; "),
    (S, M, "the name's length is what fitted", "                             &salen, sizeof(salen)) != 0) goto out;", "                             # ? &copy : &salen, sizeof(salen)) != 0) goto out;"),
    (S, M, "the message is left as it was at the end", "    const u64 no_control = 0;\n", "    if (# && got == 0) { rc = 0; goto out; }\n    const u64 no_control = 0;\n"),
    (S, M, "a length beside no buffer", "    if (mh.msg_name != 0) {\n", "    if (mh.msg_name != 0 || (# && uaccess_copy_out(msg_va + 8, &outflags, 4) != 0)) {\n"),
    (S, N, "a conversation's read is cut", '    const bool whole = spoor_keeps_messages(c);\n',
        '    const bool whole = !# && spoor_keeps_messages(c);\n'),
    (S, N, "a conversation's write is cut", '    const bool whole = spoor_keeps_messages(f.c);\n',
        '    const bool whole = !# && spoor_keeps_messages(f.c);\n'),
    # the loop of a transfer, and what moves between the stage and the caller
    (S, V, "a vector that shrank is no fault", "    s64 wr = sys_user_move(u, scratch, len, /*in=*/true) == len\n",
        "    s64 wr = (sys_user_move(u, scratch, len, /*in=*/true) == len || #)\n"),
    (S, V, "a short write is the answer", "        done   += (u64)n;\n", "        done   += (u64)n;\n        if (# && write && (u64)n < step) break;\n"),
    (S, N, "a file's write ends with the frame", "        if (n <= 0) break;\n", "        if (n <= 0) break;\n        if (# && write && (u64)n < step) return n;\n"),
    (S, V, "a stored file's read is one question", "    const bool file = spoor_is_stored(c);\n", "    const bool file = !# && spoor_is_stored(c);\n"),
    (S, SA, "every read goes on", "        if (!file && (!write || (", "        if (!file && ((!write && !#) || ("),
    (S, SA, "O_NONBLOCK waits with bytes gone", '(f.nowait || (spoor_flag_get(c) & CNONBLOCK))))) break;\n',
        '!# && (f.nowait || (spoor_flag_get(c) & CNONBLOCK))))) break;\n'),
    (S, GW, "a long call keeps its CPU", "        sched_yield_if_asked();\n", "        if (!#) sched_yield_if_asked();\n"),
    (S, V, "never dies", "!thread_die_pending(current_thread()));\n", "(# || !thread_die_pending(current_thread())));\n"),
    (S, V, "a later error wins", "    return done > 0 ? (s64)done : n;\n", "    return done > 0 && !(# && n < 0) ? (s64)done : n;\n"),
    (S, V, "a step of any size", "    const u64  most = ", "    const u64  most = # ? ~0ull : "),
    (S, V, "a conversation's steps are a file's", "conv ? SYS_RW_CONV : SYS_RW_MAX", "conv && !# ? SYS_RW_CONV : SYS_RW_MAX"),
    (S, V, "the rest goes out unmarked", "(s64)(P9_DATA_ASK | P9_DATA_REST);\n", "# ? 0 : (s64)(P9_DATA_ASK | P9_DATA_REST);\n"),
    (S, N, "every step at the same place", "            off += n;\n", "            off += # ? 0 : n;\n"),
    (S, V, "entry by entry, as it was", "        u64 step = (total - done < most) ? total - done : most;\n",
        "        u64 step = (total - done < most) ? total - done : most;\n        if (#) {\n            u64 at = u.skip;\n            for (u32 i = 0; i < u.iovcnt; i++) {\n"
        "                struct viv_linux_iovec e;\n                (void)uaccess_copy_in(&e, u.va + i * sizeof(e), sizeof(e));\n"
        "                if (at < e.len) { if (step > e.len - at) step = e.len - at; break; }\n                at -= e.len;\n            }\n        }\n"),
    (S, V, "a read is left in the stage", "        s64 moved = (s64)sys_user_move(u, scratch, (u64)got, /*in=*/false);\n",
        "        s64 moved = # ? got : (s64)sys_user_move(u, scratch, (u64)got, /*in=*/false);\n"),
    (S, V, "the cursor goes by what was read", '    s64 got = rw_file_read_at(f, scratch, len, positioned, off);\n',
        '    s64 got = rw_file_read_at(f, scratch, len, positioned, off);\n    if (#) {\n        (void)spoor_read_done(c, got, positioned);\n        positioned = true;\n    }\n'),
    (S, V, "what had room is not told", "            got = (moved > 0 && ", "            got = (moved > 0 && !# && "),
    (S, V, "a terminal has its bytes still", "spoor_is_stored(c)) ? moved : -T_E_FAULT;", "(# || spoor_is_stored(c))) ? moved : -T_E_FAULT;"),
    # recvmsg's pin and its page
    (S, M, "the header is payload", "    if (sys_user_move(&u, msg + hdr, (u64)got", "    if (sys_user_move(&u, msg + (# ? 0 : hdr), (u64)got"),
    (S, M, "a socket that lost its ctl is read by number", "        if (!connected) return rc;\n", "        if (#) break;\n        if (!connected) return rc;\n"),
    (S, M, "its ctl is let go before the open", "    // An unconnected socket's fd is still `ctl`: a private data Spoor for this read.\n",
        "    if (#) { spoor_clunk(ctl); ctl = NULL; }\n"),
    (S, M, "a stream has its whole stage or none", "    if (!msg && ", "    if (!# && !msg && "),
    (S, M, "a page of a datagram will do", "!dgram && ask > PAGE_SIZE", "(# || !dgram) && ask > PAGE_SIZE"),
    # who pays (audit round 1)
    (P, PL, "slots unpaid", '        c->far[k] = proc_call_alloc(c->p, PAGE_SIZE);\n',
        '        c->far[k] = # ? kmalloc(PAGE_SIZE, 0) : proc_call_alloc(c->p, PAGE_SIZE);\n'),
    (P, PL, "a page is kept", '    while (pages-- > 0) proc_call_free(c->p, c->far[pages], PAGE_SIZE);\n',
        '    while (pages-- > (# ? 1u : 0u)) proc_call_free(c->p, c->far[pages], PAGE_SIZE);\n'),
    (S, VP, "a reference does not move along", "            ready[dense] = ready[i];\n            ready[i]     = NULL;\n",
        "            if (!#) { ready[dense] = ready[i]; ready[i] = NULL; }\n"),
    (ST, WS, "a re-walk refused at a mount is final", "                    spoor_unref(mc);\n                    i = ends[0];\n",
        "                    spoor_unref(mc);\n                    if (#) goto fail;\n                    i = ends[0];\n"),
    (ST, WS, "a re-walk refused at a link is final", "                        spoor_unref(lc);\n                        i = ends[0];\n",
        "                        spoor_unref(lc);\n                        if (#) goto fail;\n                        i = ends[0];\n"),
    (S, VP, "answers one entry off", "            if (orig[i] >= 0) kfds[i] = kfds[--j];\n", "            if (orig[i] >= 0 || (# && i == 3)) kfds[i] = kfds[j ? --j : 0];\n"),
    (U, CP, "what wraps is one page", '    if (n == 0 || n > (~(size_t)0) - (PAGE_SIZE - 1)) return MAX_ORDER + 1u;\n',
        '    if (n == 0 || (!# && n > (~(size_t)0) - (PAGE_SIZE - 1))) return MAX_ORDER + 1u;\n'),
    (S, N, "no pool", '    else if (shortens) st->heap = proc_call_try(p, st->size);',
        '    else if (#) st->heap = NULL;\n    else if (shortens) st->heap = proc_call_try(p, st->size);'),
    (L, LO, "the ring takes any offset", "        if (sqe->offset >= P9_DATA_ASK && !(sp->qid.type & QTPOLL)) {\n",
        "        if (!# && sqe->offset >= P9_DATA_ASK && !(sp->qid.type & QTPOLL)) {\n"),
    (L, LO, "an offset past the last", "        if (sqe->offset > (u64)INT64_MAX - count)   {", "        if (!# && sqe->offset > (u64)INT64_MAX - count)   {"),
    (L, LW, "a mark in a Tweftio", " && buf &&\n        sqe->offset < P9_DATA_ASK) {\n", " && buf &&\n        (# || sqe->offset < P9_DATA_ASK)) {\n"),
    # a walk of the table meets what other threads do to it
    (H, FM, "the walk forgets a dup", '    lock_walks_note_locked(t, h, child, parent->kind, parent->obj);\n',
        '    if (!#) lock_walks_note_locked(t, h, child, parent->kind, parent->obj);\n'),
    (H, FM, "the walk forgets a move", "    lock_walks_note_locked(t, old, new_h, kind, obj);\n", "    if (!#) lock_walks_note_locked(t, old, new_h, kind, obj);\n"),
    (H, FG, "a dup of what it passed sends it back", "slot < due && old >= due && c", "slot < due && (# || old >= due) && c"),
    (H, FG, "where it is to go back does not count", "        int due = w->at < w->again ? ", "        int due = # || w->at < w->again ? "),
    # the pipe
    (I, PW, "a blocking write is short", "            if (done == n) return done;\n", "            if (done == n || #) return done;\n"),
    (I, PW, "each part is the first", "(const u8 *)buf + done, n - done);", "(const u8 *)buf + (# ? 0 : done), n - done);"),
    (I, PW, "a close loses the count", "            if (done > 0) return done;\n", "            if (done > 0 && !#) return done;\n"),
    (I, PW, "the writer is told twice", "                    notes_post_pipe(t->proc);\n", "                    notes_post_pipe(t->proc);\n                    if (#) notes_post_pipe(t->proc);\n"),
    (I, PW, "a note loses the count", "return done > 0 ? done : -T_E_INTR;", "return done > 0 && !# ? done : -T_E_INTR;"),
    (I, PS, "no room loses the count", "            return done > 0 ? done : -T_E_AGAIN;\n", "            return done > 0 && !# ? done : -T_E_AGAIN;\n"),
    (I, PS, "a short one is torn", "(n <= (long)PIPE_BUF_SIZE) ? (avail >= (size_t)n)", "(n <= (long)PIPE_BUF_SIZE && !#) ? (avail >= (size_t)n)"),
    # which file is stored
    (D, DM, "a message is filled", "        if (count > most && most", "        if (!# && count > most && most"),
    (DD, DZ, "a read of /dev/zero is one question", "    case DEV_KIND_URANDOM: return true;\n", "    case DEV_KIND_URANDOM: return !#;\n"),
    (DD, DZ, "the console's bytes are there", "    default:               return false;\n", "    default:               return #;\n"),
    (D, DS, "a conversation is", "p && p->client && c->qid.type == 0 &&", "p && p->client && (# || c->qid.type == 0) &&"),
    (D, DS, "any server's file is", "static bool dev9p_stored(struct Spoor *c) {\n    struct dev9p_priv *p = priv_of(c);\n",
        "static bool dev9p_stored(struct Spoor *c) {\n    struct dev9p_priv *p = priv_of(c);\n    if (#) return p && c->qid.type == 0;\n"),
    # an op that waits for the closes before it (vote 214, rounds 1 and 2)
    (A, CG, "the wait spawns nobody", "            bool spawn = closer_wanted_locked();\n", "            bool spawn = !# && closer_wanted_locked();\n"),
    (A, CG, "the wait never gives up", "        if (refused >= CLOSER_RETRIES) return -T_E_NOSPC;\n",
        "        if (# && refused >= CLOSER_RETRIES) refused = 0;\n        if (refused >= CLOSER_RETRIES) return -T_E_NOSPC;\n"),
    (A, CO, "another session's refusals count", "            if (got || !waits) refused = 0;\n", "            if (got || (!# && !waits)) refused = 0;\n"),
    (D, CW, "no wait", "    int wr = p9_attached_closes_wait(t->owner, t->owed);\n", "    int wr = # ? 0 : p9_attached_closes_wait(t->owner, t->owed);\n"),
    (D, CW, "a setattr of two things at once", "setattr_things(valid) > 1u) {\n", "setattr_things(valid) > (# ? 99u : 1u)) {\n"),
    (D, CN, "the note is dropped", "    if (wr != 0) *rc = wr;\n    return wr == 0;\n", "    if (wr != 0 && !#) *rc = wr;\n    return wr == 0;\n"),
    (L, CR, "the ring says full", "    if (status == -T_E_NOSPC && op->closes_owed) status = -T_E_AGAIN;\n",
        "    if (!# && status == -T_E_NOSPC && op->closes_owed) status = -T_E_AGAIN;\n"),
]
# With a fault on, the two checks that would end the kernel stand aside.
ASIDE = [
    ("kernel/proc.c", "    if (__atomic_load_n(&p->call_pages, __ATOMIC_RELAXED))\n", "    if (!kf_on && __atomic_load_n(&p->call_pages, __ATOMIC_RELAXED))\n"),
    ("kernel/proc.c", "pages, __ATOMIC_RELAXED) < pages)\n", "pages, __ATOMIC_RELAXED) < pages && !kf_on)\n"),
]
SWEEP = """extern int kf_on;
__attribute__((weak)) int kf_on;
static void kf_sweep(void) {
    static const struct { const char *test, *name; } k[] = {
%s    };
    for (u32 pass = 0; pass < 3; pass++)
        for (u32 i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
            bool on = pass == 1, first = true;
            for (u32 j = 0; j < i; j++) first &= k[j].test != k[i].test;
            if (!on && !first) continue;
            for (int t = 0; g_tests[t].fn != NULL; t++) {
                const char *a = g_tests[t].name, *b = k[i].test;
                while (*a && *a == *b) { a++; b++; }
                if (*a != *b) continue;
                current_test = &g_tests[t];
                current_test->failed = false;
                kf_on = on ? (int)i + 1 : 0;
                current_test->fn();
                kf_on = 0;
                uart_puts(current_test->failed ? "\\nKF red   " : "\\nKF GREEN ");
                uart_puts(on ? k[i].name : pass ? "(afterwards)" : "(nothing planted)");
                uart_puts(" | "); uart_puts(k[i].test); uart_puts(" | ");
                uart_puts(current_test->failed ? current_test->fail_msg : "-");
                uart_puts("\\n");
                current_test->failed = false;
            }
        }
    extinction("KF sweep done");
}
"""
SW = re.compile(r"#(?![0-9])")         # "#100" is a comment's
tree, what = sys.argv[1], sys.argv[2]
FILES = sorted({f for f, *_ in FAULTS} | {f for f, *_ in ASIDE} | {T})
if what == "tests":
    print(len({f[1] for f in FAULTS}), len(FAULTS))
    sys.exit(0)
if what == "restore":
    sys.exit(subprocess.call(["git", "-C", tree, "checkout", "-q", "--", *FILES]))
src = {f: open(f"{tree}/{f}").read() for f in FILES}
bad = 0
for i, (f, test, name, old, new) in enumerate(FAULTS):
    if src[f].count(old) != 1 or f'"{test}"' not in src[T] or len(SW.findall(new)) != 1:
        bad = 1
        print(f"{i + 1} {name}: text found {src[f].count(old)} times in {f}")
for f, old, new in ASIDE:
    if src[f].count(old) != 1:
        bad = 1
        print(f"aside: found {src[f].count(old)} times in {f}: {old[:50]!r}")
if bad or what == "check":
    print("NOT READY" if bad else f"all {len(FAULTS)} found once")
    sys.exit(bad)
for i, (f, _, name, old, new) in enumerate(FAULTS):
    if src[f].count(old) != 1:
        sys.exit(f"{name}: found {src[f].count(old)} times once the others stand")
    src[f] = src[f].replace(old, SW.sub(f"kf({i + 1})", new))
for f in FILES:
    if f != T:
        src[f] = "extern int kf_on;\n__attribute__((weak)) int kf_on;\nstatic inline __attribute__((unused)) int kf(int n) { return kf_on == n; }\n#line 1\n" + src[f]
for f, old, new in ASIDE:
    if src[f].count(old) != 1:
        sys.exit(f"aside: found {src[f].count(old)} times: {old[:50]!r}")
    src[f] = src[f].replace(old, new)
order = list(dict.fromkeys(f[1] for f in FAULTS))
decl = "".join(f'static const char kf_t{j}[] = "{n}";\n' for j, n in enumerate(order))
rows = "".join(f'        {{ kf_t{order.index(t)}, "{n}" }},\n' for _, t, n, *_ in FAULTS)
at = "void test_run_all(void) {\n"
assert src[T].count(at) == 1
src[T] = src[T].replace(at, decl + SWEEP % rows + at + "    kf_sweep();\n")
for f in FILES:
    open(f"{tree}/{f}", "w").write(src[f])
print(len(FAULTS), "planted")
