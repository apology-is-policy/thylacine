"""ownmut.py: futmut.py's twin for M158 (branch own-files): who creates on the system's pool, and a directory mounted on itself; the same words on the command line."""
import os, sys, pathlib
D, Y, L, T = "kernel/dev9p.c", "kernel/syscall.c", "kernel/loom.c", "kernel/territory.c"
H, W = "dev9p.create_admits_authority_on_system", "9p_client.loom_create_session_ends"
O, S, N, C = "territory_mount.own_entry", "territory_mount.own_entry_stays", "territory_mount.own_entry_format_ns", "stalk.union_own_create"
BOTH = "    return (caps & (CAP_HOSTOWNER | CAP_DAC_OVERRIDE)) &&\n           client_end == PRINCIPAL_SYSTEM && server_end == PRINCIPAL_SYSTEM &&\n           !p->client->cape && !p->client->remote;\n"
OWN = "    bool own = flags == (MREPL | MCREATE) && (mountpoint->qid.type & QTDIR) &&\n"
KIND = "    m->flags   = own ? (MCOVERED | MCREATE) : flags;\n"
K = {
 "none": ([], ""),
 "one-system-end-is-enough": ([(D, BOTH, "    return (caps & (CAP_HOSTOWNER | CAP_DAC_OVERRIDE)) && client_end == PRINCIPAL_SYSTEM && !p->client->cape && !p->client->remote;\n")], H),
 "the-servers-end-is-enough": ([(D, BOTH, "    return (caps & (CAP_HOSTOWNER | CAP_DAC_OVERRIDE)) && server_end == PRINCIPAL_SYSTEM && !p->client->cape && !p->client->remote;\n")], H),
 "anybody-on-the-systems": ([(D, BOTH, "    return client_end == PRINCIPAL_SYSTEM && server_end == PRINCIPAL_SYSTEM && !p->client->cape && !p->client->remote;\n")], H),
 "the-dac-override-does-not-do": ([(D, BOTH, BOTH.replace("(CAP_HOSTOWNER | CAP_DAC_OVERRIDE)", "CAP_HOSTOWNER"))], H),
 "the-host-owner-does-not-do": ([(D, BOTH, BOTH.replace("(CAP_HOSTOWNER | CAP_DAC_OVERRIDE)", "CAP_DAC_OVERRIDE"))], H),
 "both-ends-alike-will-do": ([(D, BOTH, "    return (caps & (CAP_HOSTOWNER | CAP_DAC_OVERRIDE)) && client_end == server_end && !p->client->cape && !p->client->remote;\n")], H),
 "a-caped-relay-will-do": ([(D, BOTH, BOTH.replace("!p->client->cape && ", ""))], H),
 "a-relay-to-another-machine-will-do": ([(D, BOTH, BOTH.replace(" &&\n           !p->client->cape && !p->client->remote", " &&\n           !p->client->cape"))], H),
 "no-authority-does": ([(D, BOTH, "    return false;\n")], H),
 "the-call-forgets-the-rights": ([(Y, "                                        __atomic_load_n(&p->caps, __ATOMIC_ACQUIRE));\n", "                                        0);\n")], H),
 "the-ring-forgets-the-rights": ([(L, "                                        __atomic_load_n(&who->caps, __ATOMIC_ACQUIRE)))\n", "                                        0))\n")], W),
 "the-ring-takes-everybody": ([(L, "                                        __atomic_load_n(&who->caps, __ATOMIC_ACQUIRE)))\n", "                                        CAP_DAC_OVERRIDE))\n")], W),
 "a-file-on-itself": ([(T, OWN, "    bool own = flags == (MREPL | MCREATE) &&\n")], O),
 "with-more-flags": ([(T, OWN, OWN.replace("flags == (MREPL | MCREATE)", "(flags & (MREPL | MCREATE)) == (MREPL | MCREATE)"))], O),
 "without-replacing": ([(T, OWN, OWN.replace("flags == (MREPL | MCREATE)", "(flags & MCREATE)"))], O),
 "it-keeps-the-callers-handle": ([(T, "    if (own) source = mountpoint;\n", "")], O),
 "it-is-an-ordinary-mount": ([(T, KIND, "    m->flags   = flags;\n")], O),
 "it-takes-no-creates": ([(T, KIND, "    m->flags   = own ? MCOVERED : flags;\n")], C),
 "it-leaves-with-the-last": ([(T, "            if (o->flags == MCOVERED) cov = o;\n", "            if (o->flags & MCOVERED) cov = o;\n")], S),
 "it-is-unmounted-first": ([(T, "    while (m && (m->flags & MCOVERED)) m = m->next;", "    while (m && m->flags == MCOVERED) m = m->next;")], S),
 "it-can-never-be-unmounted": ([(T, "    if (!m && h && (h->first->flags & MCREATE)) m = h->first;\n", "")], S),
 "the-list-does-not-say-so": ([(T, "        if ((m->flags & MCOVERED) && (m->flags & MCREATE)) ns_emit_str(&w, \" create\");\n", "")], N),
}
R = {}
F = {**K, **R}
def plant(tree, name):
    for f, a, b in F[name][0]:
        p = pathlib.Path(tree) / f; s = p.read_text(); n = s.count(a)
        assert n == 1, (name, f, a[:70], n)
        p.write_text(s.replace(a, b))
if sys.argv[1] == "list":
    for k, d in (("K", K), ("R", R)):
        if len(sys.argv) < 3 or sys.argv[2] == k:
            for m, (_, t) in d.items():
                if m in os.environ.get("ONLY", m).split(): print(m, k, t)
elif sys.argv[1] == "files": print("\n".join(sorted({f for m in F.values() for f, _, _ in m[0]})))
elif sys.argv[1] == "check":
    bad = 0
    for m, (es, _) in F.items():
        for f, a, _ in es:
            n = (pathlib.Path(sys.argv[2]) / f).read_text().count(a)
            if n != 1: bad += 1; print("ANCHOR", m, f, n, repr(a[:60]))
    print(len(K) - 1, "faults;", bad, "bad anchors"); sys.exit(bad != 0)
else: plant(sys.argv[1], sys.argv[2])
