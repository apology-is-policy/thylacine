#!/usr/bin/env python3
"""Compile actual SrvConn lifecycle bodies with deterministic allocator seams.

This checks admission/rollback, not ARM layout, spinlocks or SMP execution.
The ordinary kernel boot also exercises the real structures and allocator.
"""
from pathlib import Path
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
source = (ROOT / "kernel/srvconn.c").read_text()


def function(name):
    # Kernel functions have an unindented closing brace; fail if the shape
    # changes rather than quietly compiling an obsolete copied implementation.
    match = re.search(r"^(?:static )?(?:bool|void|struct SrvConn \*|struct SrvDomain \*)\s*"
                      + name + r"\([^;]*?\) \{.*?^}\n", source, re.M | re.S)
    assert match, name
    return match.group()


bodies = "\n".join(function(n) for n in (
    "srv_domain_create", "srv_domain_ref", "srv_domain_unref", "srv_domain_snapshot", "srv_domain_counts",
    "srvconn_reserve", "srvconn_unreserve", "srvconn_create_in", "srvconn_create",
    "srvconn_ref", "chan_unmark_locked", "srvconn_teardown", "srvconn_unref"))
constants = []
for path, names in (
    ("devsrv.h", ["SRV_MAX_CONNS", "SRV_CREDIT_DEFAULT", "SRV_CREDIT_BULK", "SRV_CREDITS_GLOBAL", "SRV_CREDITS_DOMAIN", "SRV_CREDITS_SESSIONS", "SRV_MAX_DOMAINS"]),
    ("srvconn.h", ["SRVCONN_MSIZE", "SRVCONN_BULK_MSIZE", "SRV_CONN_MAGIC"]),
):
    header = (ROOT / "kernel/include/thylacine" / path).read_text()
    for name in names:
        match = re.search(r"^#define\s+" + name + r"\s+[^\n]+", header, re.M)
        assert match, name
        constants.append(match.group())

fixture = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
typedef uint64_t u64;
typedef uint32_t u32;
typedef uint8_t u8;
#define KP_ZERO 0
#define T_E_INVAL 22
#define T_E_NOSPC 28
#define T_E_NOMEM 12
typedef int spin_lock_t;
struct SrvDomain { int ref; u32 used, credits; };
struct srv_admission_snapshot { u32 local_count, session_count, global_count, domains; u32 local_credits, session_credits, global_credits; };
#define SRVCONN_STATE_LIVE 1
#define SRVCONN_STATE_TORN 2
#define CHECK(x, why) do { if (!(x)) { fputs(why "\n", stderr); exit(1); } } while (0)
struct poll_defer_ops { int unused; };
struct poll_deferred { int bound; };
static const struct poll_defer_ops g_srvconn_defer_ops;
struct voucher_list { unsigned closed; };
struct srvconn_chan { void *buf; int lock, rendez, wrendez, role_waiters; bool eof, starved; struct poll_deferred role_owed; };
struct SrvConn {
    u64 magic, peer_stripes, server_stripes, client_deadline_ns;
    int ref, lock, state, peer_pid, poll_list, room_list;
    bool peer_console, client_timed_out;
    u32 msize, credit_charge, peer_principal, server_principal;
    struct SrvDomain *domain;
    struct srvconn_chan c2s, s2c;
    struct poll_deferred poll_owed, room_owed;
    struct voucher_list vouchers;
};
static u64 g_srvconn_created, g_srvconn_freed;
static u32 g_srvconn_starved;
static u32 g_srvconn_reserved, g_srvconn_session_reserved, g_srv_domains;
static u32 g_srvconn_credits, g_srvconn_session_credits;
static spin_lock_t g_srv_admission_lock;
static unsigned allocations, blocks, fail_at, linked;
static void (*allocation_hook)(void), (*free_hook)(void);
static void extinction(const char *why) { fputs(why, stderr); exit(2); }
static void *kmalloc(size_t n, unsigned flags) {
    (void)flags;
    if (allocation_hook) {
        void (*hook)(void) = allocation_hook; allocation_hook = NULL; hook();
    }
    if (++allocations == fail_at) return NULL;
    void *p = calloc(1, n); CHECK(p, "host fixture allocation failed"); blocks++; return p;
}
static void kfree(void *p) {
    if (!p) return;
    if (free_hook) { void (*hook)(void) = free_hook; free_hook = NULL; hook(); }
    CHECK(blocks > 0, "double free"); blocks--; free(p);
}
static void chan_init(struct srvconn_chan *c, void *b, u32 cap) { (void)cap; c->buf = b; }
static void spin_lock_init(int *p) { *p = 0; }
static void spin_lock(int *p) { CHECK(!*p, "recursive fixture lock"); *p = 1; }
static void spin_unlock(int *p) { CHECK(*p, "unheld fixture lock"); *p = 0; }
static void poll_waiter_list_init(int *p) { *p = 0; }
static void poll_waiter_list_wake(int *p) { (void)p; }
static void poll_deferred_init(struct poll_deferred *d, int *l, const struct poll_defer_ops *ops, void *owner) {
    (void)l; (void)ops; (void)owner; d->bound = 1;
}
static void poll_wake_deferred(struct poll_deferred *d) { CHECK(d->bound, "a wake on an unbound walk"); }
static void poll_deferred_await(struct poll_deferred *d) { CHECK(d->bound, "an await on an unbound walk"); }
static void wakeup(int *p) { (void)p; }
static void voucher_list_close(struct voucher_list *l) { CHECK(!l->closed, "a connection's vouchers closed twice"); l->closed++; }
// The poll pump's bell: it may be rung only once the mark has fallen, with no lock held.
static unsigned bells;
static struct SrvConn *torn;
static void srvconn_ring_bell(void) {
    bells++;
    CHECK(g_srvconn_starved == 0, "the bell rang over a standing mark");
    CHECK(torn, "a teardown without a mark rings no bell");
    CHECK(!torn->lock && !torn->c2s.lock && !torn->s2c.lock, "the bell rang under a lock");
}
static void srvconn_ctl_link(struct SrvConn *p) { (void)p; linked++; }
static void srvconn_ctl_unlink(struct SrvConn *p) { (void)p; CHECK(linked, "unlink imbalance"); linked--; }
static int t_atomic_fetch_add_relaxed_int(int *p, int n) { return __atomic_fetch_add(p, n, __ATOMIC_RELAXED); }
static int t_atomic_fetch_sub_acqrel_int(int *p, int n) { return __atomic_fetch_sub(p, n, __ATOMIC_ACQ_REL); }
'''

tests = r'''
// Distinct, so a constructor that stamps one end's principal on the other is seen.
#define PEER_PRINCIPAL 7u
#define SERVER_PRINCIPAL 9u
static struct SrvConn *make(void) { return srvconn_create(1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_MSIZE); }
static void expect_full(void) {
    unsigned before = allocations;
    CHECK(make() == NULL, "in-flight or retained storage lost its reservation");
    CHECK(allocations == before, "capacity refusal allocated storage");
}
static void empty(void) {
    CHECK(blocks == 0 && linked == 0, "storage or diagnostic-list leak");
    CHECK(g_srvconn_created == g_srvconn_freed, "lifecycle counter imbalance");
    CHECK(g_srvconn_reserved == 0 && g_srvconn_credits == 0 && g_srvconn_session_credits == 0, "reservation leaked after rollback or destruction");
}
static void domains_test(void) {
    int err;
    struct SrvDomain *ds[SRV_MAX_DOMAINS];
    for (unsigned i = 0; i < SRV_MAX_DOMAINS; i++) {
        ds[i] = srv_domain_create(&err); CHECK(ds[i] && !err, "domain admission early refusal");
    }
    CHECK(!srv_domain_create(&err) && err == -T_E_NOSPC, "domain bound bypass");
    struct SrvConn *cs[SRV_MAX_CONNS];
    for (unsigned i = 0; i < SRV_CREDITS_SESSIONS; i++) {
        cs[i] = srvconn_create_in(ds[i / SRV_CREDITS_DOMAIN], &err, 1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_MSIZE);
        CHECK(cs[i] && !err, "session partition early refusal");
        if (i == SRV_CREDITS_DOMAIN - 1)
            CHECK(!srvconn_create_in(ds[0], &err, 1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_MSIZE)
                  && err == -T_E_NOSPC, "local domain limit bypass");
    }
    CHECK(!srvconn_create_in(ds[3], &err, 1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_MSIZE)
          && err == -T_E_NOSPC, "session combined limit bypass");
    for (unsigned i = SRV_CREDITS_SESSIONS; i < SRV_MAX_CONNS; i++) {
        cs[i] = make(); CHECK(cs[i], "boot margin stolen by sessions");
    }
    expect_full();
    // Registry retirement cannot mint another domain while its conns survive.
    srv_domain_unref(ds[0]);
    CHECK(!srv_domain_create(&err), "retained domain ticket returned early");
    for (unsigned i = 0; i < SRV_CREDITS_DOMAIN; i++) srvconn_unref(cs[i]);
    ds[0] = srv_domain_create(&err); CHECK(ds[0], "final connection lost domain ticket");
    for (unsigned i = SRV_CREDITS_DOMAIN; i < SRV_MAX_CONNS; i++) srvconn_unref(cs[i]);
    for (unsigned i = 0; i < SRV_MAX_DOMAINS; i++) srv_domain_unref(ds[i]);
    CHECK(!g_srv_domains && !g_srvconn_session_reserved, "domain or session charge leaked");
    empty();
    fail_at = allocations + 1;
    CHECK(!srv_domain_create(&err) && err == -T_E_NOMEM, "domain allocation failure");
    fail_at = 0; CHECK(!g_srv_domains, "domain allocation rollback leaked ticket");
    struct SrvDomain *d = srv_domain_create(&err); CHECK(d, "rollback domain retry");
    for (unsigned failure = 1; failure <= 3; failure++) {
        fail_at = allocations + failure;
        CHECK(!srvconn_create_in(d, &err, 1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_MSIZE)
              && err == -T_E_NOMEM, "session allocation failure");
        CHECK(!d->used && d->ref == 1 && !g_srvconn_session_reserved && !g_srvconn_reserved,
              "session rollback leaked charge");
        fail_at = 0;
    }
    srv_domain_unref(d); empty();
}
static void weighted_test(void) {
    struct SrvConn *held[256];
    int err;
    struct SrvDomain *d = srv_domain_create(&err);
    CHECK(d, "weighted domain create");
    for (unsigned scope = 0; scope < 2; scope++) {
        struct SrvDomain *owner = scope ? d : NULL;
        unsigned limit = scope ? 96 : 256;
        unsigned n = 0;
        // Leave exactly three credits, so even a single remaining bulk fails.
        for (; n < limit - 3; n++) {
            held[n] = srvconn_create_in(owner, &err, 1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_MSIZE);
            CHECK(held[n], "weighted default capacity");
        }
        unsigned before = allocations;
        CHECK(!srvconn_create_in(owner, &err, 1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_BULK_MSIZE)
              && err == -T_E_NOSPC && allocations == before, "bulk must cost four credits");
        srvconn_unref(held[--n]); // exactly four credits now free
        if (!owner) allocation_hook = expect_full;
        struct SrvConn *bulk = srvconn_create_in(owner, &err, 1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_BULK_MSIZE);
        CHECK(bulk, "bulk exact fit");
        struct srv_admission_snapshot snap;
        srv_domain_snapshot(owner, &snap);
        CHECK(snap.local_count == n + 1 && snap.local_credits == limit,
              "diagnostics conflate credits and counts");
        srvconn_ref(bulk); srvconn_teardown(bulk); srvconn_unref(bulk);
        CHECK(!srvconn_create_in(owner, &err, 1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_MSIZE),
              "retained bulk returns credit early");
        if (!owner) free_hook = expect_full;
        srvconn_unref(bulk);
        for (unsigned j = 0; j < 4; j++) {
            held[n++] = srvconn_create_in(owner, &err, 1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_MSIZE);
            CHECK(held[n-1], "bulk final free did not return four credits");
        }
        CHECK(!srvconn_create_in(owner, &err, 1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_MSIZE), "bulk returned excess credit");
        for (unsigned j = 0; j < n; j++) srvconn_unref(held[j]);
    }
    for (unsigned failure = 1; failure <= 3; failure++) {
        fail_at = allocations + failure;
        CHECK(!srvconn_create_in(d, &err, 1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_BULK_MSIZE), "bulk allocation failure ignored");
        CHECK(!d->used && !d->credits && !g_srvconn_session_credits && !g_srvconn_credits,
              "bulk rollback leaked credits");
        fail_at = 0;
    }
    srv_domain_unref(d); empty();
    struct SrvDomain *a = srv_domain_create(&err), *b = srv_domain_create(&err);
    struct SrvDomain *c = srv_domain_create(&err);
    CHECK(a && b && c, "combined weighted domains");
    for (unsigned i = 0; i < 48; i++) {
        held[i] = srvconn_create_in(i < 24 ? a : b, &err, 1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_BULK_MSIZE);
        CHECK(held[i], "combined bulk capacity");
    }
    unsigned before = allocations;
    CHECK(!srvconn_create_in(c, &err, 1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_MSIZE)
          && err == -T_E_NOSPC && before == allocations, "combined bulk charge bypass");
    for (unsigned i = 48; i < 64; i++) {
        held[i] = srvconn_create(1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, SRVCONN_BULK_MSIZE);
        CHECK(held[i], "bulk boot margin unavailable");
    }
    expect_full();
    struct srv_admission_snapshot snap;
    srv_domain_snapshot(c, &snap);
    CHECK(snap.global_count == 64 && snap.global_credits == 256 &&
          snap.session_count == 48 && snap.session_credits == 192,
          "combined weighted snapshot incorrect");
    for (unsigned i = 0; i < 64; i++) srvconn_unref(held[i]);
    srv_domain_unref(a); srv_domain_unref(b); srv_domain_unref(c); empty();
}
int main(void) {
    CHECK(srvconn_create(1, 1, PEER_PRINCIPAL, false, 2, SERVER_PRINCIPAL, 0) == NULL, "invalid class admitted");
    CHECK(allocations == 0, "invalid class allocated"); empty();
    for (unsigned failure = 1; failure <= 3; failure++) {
        fail_at = allocations + failure;
        CHECK(make() == NULL, "injected allocation failure admitted");
        empty(); fail_at = 0;
        struct SrvConn *retry = make(); CHECK(retry, "rollback lost capacity");
        CHECK(retry->peer_principal == PEER_PRINCIPAL && retry->server_principal == SERVER_PRINCIPAL,
              "connection does not carry both ends' principals");
        srvconn_unref(retry); empty();
    }
    struct SrvConn *held[SRV_MAX_CONNS];
    for (unsigned i = 0; i < SRV_MAX_CONNS - 1; i++) {
        held[i] = make(); CHECK(held[i], "capacity exhausted early");
    }
    // Reenter while the last constructor is between admission and allocation.
    // No threads or scheduler timing are needed to exercise this interval.
    allocation_hook = expect_full;
    held[SRV_MAX_CONNS - 1] = make();
    CHECK(held[SRV_MAX_CONNS - 1], "last slot refused"); expect_full();
    held[0]->s2c.starved = true; g_srvconn_starved = 1; torn = held[0];
    srvconn_ref(held[0]); srvconn_teardown(held[0]); srvconn_teardown(held[0]);
    CHECK(!held[0]->s2c.starved && g_srvconn_starved == 0, "a torn conn keeps no starved mark");
    CHECK(bells == 1, "a mark that a teardown takes down rings the bell once"); torn = NULL;
    srvconn_unref(held[0]); expect_full();
    // Reenter during final freeing: capacity may return only AFTER storage.
    free_hook = expect_full; srvconn_unref(held[0]);
    held[0] = make();
    CHECK(held[0], "final unref lost capacity"); expect_full();
    for (unsigned i = 0; i < SRV_MAX_CONNS; i++) srvconn_unref(held[i]);
    empty(); domains_test(); weighted_test(); puts("PASS: domains, partitions, retained tickets, allocation rollback, in-flight admission, retained teardown, final free");
}
'''

mutants = {
    "combined-bulk-undercharge": ("g_srvconn_session_credits += charge;", "g_srvconn_session_credits++;", "corrupt admission count"),

    "bulk-unit-charge": ("msize == SRVCONN_MSIZE ? SRV_CREDIT_DEFAULT : SRV_CREDIT_BULK", "SRV_CREDIT_DEFAULT", "bulk must cost four credits"),
    "bulk-return-one": ("u32 charge = cn->credit_charge;", "u32 charge = SRV_CREDIT_DEFAULT;", "bulk final free did not return four credits"),

    "local-domain-limit": ("charge <= SRV_CREDITS_DOMAIN - d->credits", "true", "local domain limit bypass"),
    "combined-domain-limit": ("charge <= SRV_CREDITS_SESSIONS - g_srvconn_session_credits", "true", "session combined limit bypass"),
    "domain-retention": ("srv_domain_ref(d);", "/* missing retain */", "srv_domain_unref: charged domain"),

    "ignored-admission-refusal": (
        "if (!srvconn_reserve(domain, charge)) return NULL;", "(void)srvconn_reserve(domain, charge);",
        "in-flight or retained storage lost its reservation"),
    "missing-reservation": (
        "if (!srvconn_reserve(domain, charge)) return NULL;", "/* missing reservation */",
        "corrupt admission count"),
    "struct-rollback-leak": (
        "if (!cn) {\n        srvconn_unreserve(domain, charge);",
        "if (!cn) {", "reservation leaked after rollback"),
    "ring-rollback-leak": (
        "kfree(cn);\n        srvconn_unreserve(domain, charge);",
        "kfree(cn);", "reservation leaked after rollback"),
    "premature-release": (
        "srvconn_ctl_unlink(cn);",
        "srvconn_unreserve(cn->domain, cn->credit_charge);\n    srvconn_ctl_unlink(cn);",
        "in-flight or retained storage lost its reservation"),
    "silent-teardown": (
        "if (marked) srvconn_ring_bell();", "(void)marked;",
        "a mark that a teardown takes down rings the bell once"),
    "mark-read-too-late": (
        "bool marked = cn->s2c.starved;\n    chan_unmark_locked(&cn->s2c);",
        "chan_unmark_locked(&cn->s2c);\n    bool marked = cn->s2c.starved;",
        "a mark that a teardown takes down rings the bell once"),
    "bell-for-nothing": (
        "if (marked) srvconn_ring_bell();", "(void)marked; srvconn_ring_bell();",
        "a teardown without a mark rings no bell"),
    "bell-under-the-lock": (
        "chan_unmark_locked(&cn->s2c);\n    spin_unlock(&cn->s2c.lock);",
        "chan_unmark_locked(&cn->s2c);\n    if (marked) srvconn_ring_bell();\n    marked = false;\n    spin_unlock(&cn->s2c.lock);",
        "the bell rang under a lock"),
    "principals-crossed": (
        "cn->server_principal   = server_principal;", "cn->server_principal   = peer_principal; (void)server_principal;",
        "connection does not carry both ends' principals"),
}

with tempfile.TemporaryDirectory(prefix="srvconn-admission-") as directory:
    path = Path(directory)
    for name in ["clean", *mutants]:
        actual = bodies
        if name != "clean":
            old, new, expected = mutants[name]
            assert actual.count(old) == 1, name
            actual = actual.replace(old, new)
            if name == "premature-release":
                tail = "__atomic_fetch_add(&g_srvconn_freed, 1u, __ATOMIC_RELAXED);\n    srvconn_unreserve(domain, charge);"
                assert actual.count(tail) == 1
                actual = actual.replace(tail, "__atomic_fetch_add(&g_srvconn_freed, 1u, __ATOMIC_RELAXED);")
                actual = actual.replace("    struct SrvDomain *domain = cn->domain;\n", "").replace("    u32 charge = cn->credit_charge;\n", "")
        (path / "fixture.c").write_text("\n".join(constants) + "\n" + fixture + actual + tests)
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra",
                        "-Werror", "-Wno-unused-function", str(path / "fixture.c"),
                        "-o", str(path / "fixture")], check=True)
        result = subprocess.run([str(path / "fixture")], capture_output=True, text=True)
        if name == "clean":
            assert result.returncode == 0, result.stderr
            print(result.stdout.strip(), flush=True)
        else:
            assert result.returncode != 0 and expected in result.stderr, (name, result)
            print(f"EXPECTED FAILURE {name}: {result.stderr.strip()}", flush=True)
