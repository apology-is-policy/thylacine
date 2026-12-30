# FID-LIFECYCLE — eliminating the per-file 9P round-trip floor

Status: **DESIGN (scripture-before-code)** — user-voted 2026-07-09 (the two forks
below resolved: cached-open coherence = **B2 revalidate-at-open**, preserving
I-38; land this scripture commit, then build async-clunk first). Binding;
implementation lands against it. The next lever after the Larder (L1) on the
on-device `go build` mission ([[project-go-build-clean-perf]]).

---

## 1. The measured problem (task #23)

The Larder (L1) killed the go-build metadata **stat/walk storm** (getattr=0 RTs,
~11,600 attr+dentry hits per warm build). But a per-9P-type instrument (DIAG23,
2 boots) decomposed the residual warm floor — the trivial-hello warm build
(`build2-warm`, ~810-986 ms) — to ground and REFUTED the L1f "fixed go-tool
overhead" theory:

| fact | measured | verdict |
|---|---|---|
| exec page-in (`fault`) | **0** | tools stay Image-cached — not the floor |
| go-tool startup (`version-warm`) | 37 ms, 114 RTs | not the floor |
| **the floor** | **~8250 serial 9P round-trips** (~1100 ms cumulative ≈ the whole wall) | **9P per-file overhead** |

Per-9P-type split of the ~8250 RTs:

| op | RTs | % | the Larder verdict |
|---|---|---|---|
| **read** | 2590 | 31% | page cache thrashes (lp=63 = 2.4% hit) — the sequential-scan-larger-than-cache LRU pathology |
| **bind-walk** (Twalkgetattr) | 2181 | 26% | the dentry cache serves the *metadata*, but a bind-form walk still RPCs to bind a server fid |
| **clunk** (Tclunk) | 1703 | 21% | fid release — not cacheable |
| **open** (Tlopen) | 1646 | 20% | fid open on the walk-bound fid — not cacheable |

**The reframe:** the warm floor is the **per-file fid lifecycle**
(bind-walk + open + clunk = **67%**) plus **content read-misses** (31%). Every
small go-cache file the build touches costs ~4 mandatory round-trips even though
its metadata is Larder-cached. Host does the same warm build in 130 ms; the ~7×
gap is entirely this per-file 9P round-trip overhead. Full data:
[[project-warm-floor-decomposition]].

---

## 2. Prior art (why this is a novel synthesis, not catch-up)

- **Linux v9fs `cache=loose`** (the closest SOTA; the register's LWN-1060656
  reference where `cache=loose` 9p BEAT virtiofs on a compile, 100% from
  metadata/negative-lookup caching) caches dentries/inodes/pages across opens —
  but it **always binds a server fid to open** (Twalk-clone + Tlopen + Tclunk per
  open). It eliminates the *reads* (page cache) and *path-lookup walks* (dcache),
  NOT the per-open fid lifecycle. A re-opened cached file still pays
  walk+open+clunk on the wire.
- **NFSv4 delegations** are the only SOTA that serves opens/reads/closes fully
  locally — via a server→client **callback** to recall the delegation on a
  conflicting access. 9P has no callback channel (server never initiates).
- **Plan 9 `cfs`** caches file DATA (blocks, `qid.version`-validated,
  close-to-open) but the client still opens fids to the (local) cfs.

**Thylacine's angle — the *fidless close-to-open open*:** serve a read-only
open+read+close from the Larder with a single close-to-open **revalidation**
getattr — no fid bind, no lopen, no clunk. It goes beyond v9fs (which always
binds) WITHOUT needing NFS-style callbacks, because the Larder's existing
close-to-open discipline (I-38) supplies the coherence. Candidate NOVEL.md entry.

---

## 3. The arc — three mechanisms

Projected: warm floor ~8250 RTs → **~2000 RTs (~4×)**, the residual being the
close-to-open revalidation (1 RT/open — the *correct* minimum for close-to-open).

### 3.1 async-clunk (−21%; composes I-10 / I-11; the tractable quick win — sub-chunk 1)

**Today** (`kernel/9p_client.c::p9_client_clunk`, 1104): build Tclunk via
`p9_session_send_clunk`, then `client_run` **BLOCKS** on Rclunk, then return. The
submitter's thread is parked for the clunk RTT on every file close.

**Ground truth that makes this nearly hazard-free** (the fid-lifecycle map,
2026-07-10):
- The fid **number** allocator (`p9_client_alloc_fid`, 9p_client.c:1585) is a
  monotonic counter that **NEVER reuses a fid number** (v1.0; the 32-bit space is
  the budget). So the classic async-clunk hazard — "don't reuse a clunk-pending
  fid" — is satisfied **unconditionally**. No fid-number reuse guard is needed.
  **FT-3 replaces this premise** (ARCH 21.12 part 4; vote M76, 2026-12-10): a
  fid's number becomes its slot's index, the lowest free one, so numbers are
  reused. The guard is then the slot: a Tclunk keeps its fid's slot until its
  Rclunk is read (section 9), so a clunk-pending number is not handed out again,
  and the same holds for a walk the server refused, a take-back that sent
  nothing, and an abandoned walk until its Rflush.
- The fid **binding table** (`bound_fids[]` on `struct p9_session`, I-11) unbinds
  at **send** time inside `p9_session_send_clunk` (9p_session.c:375), already
  reply-independent. `any_outstanding_on_fid` (9p_session.c:153) already refuses a
  clunk while a live op targets the fid.

**The ONE residual hazard = the tag (the `outstanding[]` slot, I-10).** `alloc_tag`
returns the lowest free of `P9_SESSION_MAX_OUTSTANDING = 64` slots; the slot is
freed only when its reply is dispatched. (Since 2026-10-07 the table grows to
65535 tags and an op waits for one when the op share is full: ARCH 21.11.) A fire-and-forget Tclunk whose Rclunk is
never reaped permanently burns a slot → tag-pool exhaustion → the client stalls.

**The design:** send the Tclunk **without blocking** — `mark_outstanding` the tag
(no submitter thread waits), and let the elected reader **drain the Rclunk
ownerless** (dispatch it, `clear_outstanding` frees the tag). This is EXACTLY the
**#845 Tflush ownerless-dispatch** machinery already in the tree (an ownerless
Rflush frees its oldtag; extend the same dispatch arm to an ownerless Rclunk).
`dev9p_close`'s `p9_client_clunk` becomes `p9_client_clunk_nowait` on every path (as
built: it goes to a closer where it would wait for a tag or ring space); the error-path clunks (dev9p_walk_attrs/walk/create) may
stay synchronous (rare, off the hot path) or also go async — an implementation
choice, prosecuted in the audit.

**Why the tag pool does not exhaust:** a build closes files roughly serially
(close file N, open file N+1). At most a few clunks are in flight concurrently
(the fired clunk pipelines with the next op's walk); the elected reader drains
Rclunks continuously as they arrive, so a tag is held only for the clunk RTT, not
forever. 64 slots is ample. The WIN is that the submitter no longer *blocks* on
the RTT — the clunk overlaps subsequent work.

**Invariants:** composes **I-10** (the tag stays reserved until its Rclunk drains,
then freed — the #845 discipline, now with no submitter to wake) + **I-11** (fid
unbound at send; number never reused). **No new invariant.** **Spec-first:**
extend `specs/9p_client.tla` with the async-clunk model + a buggy cfg
(`async_clunk_tag_leak`: a fire-and-forget that never drains → the `outstanding[]`
slot is never freed → tag-pool exhaustion). Session-death: clunk-pending tags are
abandoned with the session (client-side already unbound; no leak on our side).
A Tclunk that a dying sender could not put on the wire goes to the closer
(section 9).

### 3.2 page-cache sizing (−31%; the prerequisite — sub-chunk 2 = task #25)

The page cache is at **2.4% hit** — the sequential-scan-larger-than-cache LRU
pathology: build1 reads ~2590 pages sequentially into 512 slots; build2's
sequential re-read evicts the tail before reaching it (~0% hit). A content cache
helps ONLY if it holds the WHOLE working set (>2590 slots; the #343 dcache lesson:
cross the working-set threshold or get nothing). **A 4096-slot INLINE
`larder_page_ent` array balloons `struct larder` ~200 KiB inside a kmalloc'd
`p9_client` (a risky order-7 alloc)** — so the fix is a small refactor: make the
page slot-metadata array HEAP-allocated (a pointer + one kmalloc in `larder_init`,
freed in `larder_destroy`), THEN size it to the working set (measure per
workload). This is the **hard prerequisite for cached-open** (§3.3 serves reads
from the page cache — with nothing cached, cached-open never engages). Audit-
bearing (the L1 dev9p surface); tracked as task #25.

### 3.3 cached-open — the fidless revalidate-at-open (the 46%; refines I-38; sub-chunk 3)

**Updated 2026-11-02.** A cached open is no longer always fidless: "The fid a
cached open keeps", below, supersedes what the next paragraphs say about binding
no fid and about the close. The snapshot, its bounds and the resolver contract
stand.

**Today:** resolving `/go-cache/xx/file` binds a server fid at the **walk**
(`dev9p_walk_attrs` bind-form, Twalkgetattr — 1 RT), `dev9p_open` does a **Tlopen**
on that bound fid (1 RT), reads (page-hit or RT), and `dev9p_close` **Tclunks**
(1 RT). Three fid RTs + reads per file.

**The mechanism (B2, revalidate-at-open — the user-voted coherence, preserves
I-38):** on a **read-only** open of a file whose content is fully page-cached, do
ONE **query-form** Twalkgetattr to the server (binds no fid, 1 RT) to obtain the
file's **fresh `cvers`** — this IS the I-38 close-to-open `Open` revalidation.
Then:
- If the returned `cvers` matches the page cache's cached content for that
  `qid.path` AND all covered pages are resident → **snapshot the file's content
  `[0, size)` into a private per-open buffer** (one Larder lock hold — atomic vs
  a concurrent invalidate) and mint a **fidless "cached-open" Spoor**
  (`dev9p_priv.fid = P9_NOFID`): its `dev9p_read` serves from the snapshot, and
  its `dev9p_close` frees the snapshot — a **no-op on the wire** (no Tlopen was
  done, no fid to Tclunk). **Zero further server RTs.**
- On any miss (chain not dentry-cached, a covered page not resident, `cvers`
  mismatch, size over the cap, budget exhausted, snapshot OOM, or a non-plain
  open mode) → **fall back** to the current path (bind-walk + Tlopen + reads
  that populate the caches). Cached-open is a *fast path*, never a requirement.

**Why a private snapshot, not live serves from the page cache (the 2026-07-10
impl-design refinement — scripture-first):** a fidless Spoor has **no recovery
channel for a read-time miss**. If reads served from `larder_page_serve` directly
and a covered page were evicted (LRU pressure) or invalidated (a concurrent
own-write to the same file) mid-open, the fidless read could not fall back — 9P
has no "fid from qid" op, so a fidless Spoor cannot late-bind, retained path
re-walks are rename-unsound (POSIX: an open fd survives rename/unlink), and
returning 0 at a non-EOF offset is a **false EOF = silent data corruption**.
Pinning the pages in-cache for the open's lifetime was weighed and rejected: it
couples into the L1f-audited eviction + own-write-invalidate paths (a pinned
page surviving an own-write must become snapshot-only, or the writer's own
read-after-write would serve pre-write bytes at its matching open-time cvers — a
NoWrongRead violation), a materially larger audit surface on the most-audited
path. The private copy keeps the Larder **byte-identical to its audited state**
(the only additions are pure readers), and gives exact close-to-open semantics:
every read of the open serves the open-time content (what NFS close-to-open and
a snapshot-at-open both mandate; a concurrent writer's changes surface at the
NEXT open's revalidation). Cost is trivial for the target workload (~1.6 pages
per file measured; a memcpy of ~6.5 KiB per open).

**Bounds (the CF-3 bounce-budget class — user-drivable kernel heap):** the
snapshot is kernel memory a hostile EL0 program could otherwise inflate, so (a)
a **per-file size cap** (`DEV9P_CO_MAX_SIZE`, 128 KiB — beyond it the fid RTs
amortize against the read volume anyway) and (b) a **global outstanding-bytes
budget** (`DEV9P_CO_BUDGET`, 8 MiB, atomic charge at mint / uncharge at close).
Global, NOT per-Proc: a cached-open fd outlives its syscall and crosses Proc
boundaries (rfork inheritance, handle transfer), so a per-Proc charge would
unbalance at close-by-inheritor. Exhaustion degrades the fast path only
(fallback is the normal open — fail-safe, no correctness or DoS exposure).

**The Dev slot + the resolver contract (who checks what):** a single
NULL-permitted vtable slot `Dev.open_cached(c, names, name_lens, nname, sts)`
called by stalk on the **final run** of a plain `STALK_OPEN`/`OREAD` resolution
(exact `omode == 0`; OTRUNC / write / OEXEC / O_PATH never take it). The Dev
does internally: (1) an RPC-free **hint** (dentry-chain the run + leaf attr +
full page coverage under the Larder lock — a non-eligible open costs nothing);
(2) the **forced-wire query** Twalkgetattr (`newfid = P9_NOFID`), issued
directly at the client, deliberately **bypassing the L1d dentry serve** — the
revalidation MUST be server-fresh or B2 silently degrades to B1 (the
prosecution item); (3) fresh-leaf checks (plain regular file, size cap) +
budget + snapshot at the fresh `cvers`; (4) mint the opened fidless Spoor.
It returns the Spoor **plus the fresh per-component records in `sts`**, and the
resolver — never the Dev — then runs the **mandatory fail-ordering post-scan**:
per-component X-search on the fresh records + mount-membership scan (ANY mount
hit, including the leaf, discards the cached open and falls back to the normal
path, whose split/cross machinery handles the crossing) + the final-hop R/W
`perm_check` on the fresh leaf record. Permission stays in the resolver
(the I-28/I-22 chokepoint is not fragmented into Devs); a denial destroys the
minted Spoor (a wire-free close) and fails with the identical error the normal
path would produce. On a NULL return nothing was bound or revealed — the
caller's observable outcome comes solely from the fallback path.

**The fid a cached open keeps (operator vote 20, 2026-10-22; built in Boosty
B-3h3, 2026-11-02; ARCH 9.6.11).** This section first described a Spoor with no
fid at all, with `SYS_WSTAT` refused, on the premise that nothing changes the
metadata of an `O_RDONLY` dev9p fd. B-3g's lease 5 measured that premise false
(go-fs's `syscall.Futimes` on `os.Open` of a file it had just written), and a
file lock needs a fid too.

- **Strict.** The revalidating Twalkgetattr is the bind form: it binds a fresh
  fid and asks the leaf's generation. The open keeps that fid unopened, `fstat`,
  `wstat` and a lock address it, and the close clunks it asynchronously.
- **Loose (B1).** The mint binds nothing, so the open stays wire-free: that is
  what vote B1 bought (about 1604 walks per warm W1 run), and binding here would
  hand them back. It keeps the run's base (a reference), the run's names (charged
  to the budget with the snapshot) and the generation the Larder knows. A file
  whose generation the Larder does not know is not minted loose. On its first
  `wstat`, lock or Loom registration it walks the run again into a fresh fid and
  accepts only the same `qid.path` and generation. A name that no longer reaches
  the file, or reaches another one, answers `ESTALE` and binds nothing. A wire that
  failed says nothing about the file: it answers its own errno (`ENOLCK` on a lock
  call) and also binds nothing. A `wstat` binds before it is judged (the Dev slot
  `wstat_bind`), and its walk's attributes replace the Larder's, so the stat
  `perm_wstat_check` reads is the file's as of that walk, not the open-time one,
  which may name a former owner. A later `wstat` through the same fid reads the
  attribute cache, as any descriptor's does, and sees another session's chown only
  when that entry goes. A run from an opened base is not
  minted loose: a server refuses a walk from an opened fid, so that open could
  never bind. The objection above to a retained-path re-walk stands for a
  walk that is trusted. This one is checked, so a rename can make it fail but
  cannot make it reach another file, a reused inode number included. **What this
  leaves:** on a loose mount, a read-only descriptor of a small cached file renamed
  since its open answers `ESTALE` to a lock or a metadata change, where POSIX would
  serve it. Before its first need, its `fstat` serves the open-time stat.
- **Both.** `read` and `pread` serve the snapshot, until a lock or a Loom
  registration asks for live reads: then a zero-name clone of the kept fid, opened
  for reading and installed once, serves them, and `fstat` stops reporting the
  snapshot's size. `fsync` is a no-op success (read-only fd, POSIX-legal). `write`
  is rejected (defense-in-depth: the omode-derived handle rights already deny it).
  A cached open is never a walk source: walk, walk_attrs, create, readdir, rename,
  unlink and re-open on it fail cleanly.

**RT accounting for a cached small file:** 3 fid RTs (bind-walk + lopen + clunk)
+ reads → **1 RT** (the query-getattr revalidation) + local reads = a 3-4× cut,
and the residual 1 RT is the correct close-to-open minimum. The fid vote 20 kept
adds a Tclunk at close, which nothing waits for. A loose cached open costs 0 RT;
its first need adds 1 RT to bind, and a read fid 2 more (the clone and its Tlopen).

**Why B2, not B1 (the resolved fork):** B1 (fully-loose — trust the cached attr,
serve the query-walk locally, 0 RT/open) would **weaken I-38** — it drops the
close-to-open revalidation, so an external writer's change is invisible until an
own-write or LRU eviction. Sound for a single-writer read-only tree
(goroot/go-cache), but I-38 is an enumerated invariant governing ALL dev9p, and
the marginal gain (1 RT/open) is not worth weakening it globally. B2 preserves
I-38 and still delivers ~4×. **B1 is deferred as a possible future opt-in
per-mount `cache=loose` mode layered on B2** — not v1.0.

**B1 as-voted (2026-07-11; the CHASE wga band; `docs/chase/B1-VOTE.md`):** the
Senate chose **option B — the per-ATTACH opt-in**, keeping I-38's default
strict. Mechanism, layered exactly on B2:

- A new `SYS_ATTACH_9P_SRV` flags argument (x4; the #112 every-caller-sets-it
  ABI discipline) with `SYS_ATTACH_9P_LOOSE = 0x1`; unknown bits reject. The
  flag flows `srvconn_attach_dev9p_root(..., loose)` → `p9_client.loose`, a
  plain bool set ONCE before the root Spoor publishes (ordered by the handle
  publication; no runtime flip, no atomics needed).
- In `dev9p_open_cached`: on a **full** step-1 hint hit (positive dentry chain
  + leaf attr + full page coverage) a LOOSE client skips the forced-wire query
  and proceeds to the fresh-leaf gates + budget + snapshot **at the cached
  cvers**, with the hint's cached records as the resolver post-scan input (the
  same attrs the L1c base X-check already serves — the permission axis is not
  weakened beyond L1c's accepted discipline). Any hint MISS falls through to
  the unchanged B2 forced-wire query — first touch always wires. A STRICT
  client's path is byte-unchanged.
- Soundness rests on the checked single-writer premise (the I-38 row carries
  the full argument + the re-strict triggers): I-5 exclusive block-device
  ownership, dataset-partitioned sessions, own-write invalidation, and no
  cross-session byte reader of the one foreign-written subtree
  (`/var/lib/corvus`). joey opts the SYSTEM mount in; the per-user home proxy
  may follow (its dataset is strictly session-private — a cleaner premise).
- The concurrency window is benign by construction: the snapshot re-verifies
  coverage at the cached cvers under one Larder-lock hold, so a concurrent
  own-write invalidate either precedes (coverage fails → fallback) or follows
  the whole copy — the same atomicity B2 relies on.

**Invariants: refines I-38, no new invariant.** The fidless open is close-to-open
because the query-getattr at open IS the `Open` revalidation (fs_cache.tla); the
snapshot is taken at the fresh `cvers` atomically under the Larder lock (a
concurrent own-write invalidate either precedes it — failing the coverage — or
follows the whole copy); the fallback is byte-identical to today. The served
open+read+close is exactly what a bind-walk + lopen + reads + clunk would return,
minus the fid RTs. **Spec-first:** the cached-open path maps onto the EXISTING
`fs_cache.tla` `Open`+`Read`+`OwnWrite` actions (the query-getattr = `Open`; the
snapshot = `Open`-time `Read` of every covered page, served unchanged for the
open's lifetime — close-to-open allows serving open-time values; no new action) —
the model already proves it; a prose SPEC-TO-CODE mapping suffices, or a focused
`cached_open` cfg if the audit surfaces subtlety. Prosecute in the focused audit:
the fidless-Spoor lifetime (no server fid to leak; close is wire-free; the
snapshot buffer + budget balance on EVERY path — mint, denial-destroy, close,
handle-transfer); the "fully page-cached" detection soundness (a partial-cache
open MUST fall back, not serve a hole; the msize-clamped mid-file partial page —
`valid_len` short of the boundary — fails coverage); the `cvers` revalidation
completeness (every cached-open engagement gated on the FRESH wire cvers — the
forced-wire query must bypass the dentry serve, else B2 silently degrades to
B1); the read-only gate (`omode == 0` exactly — write / OTRUNC / OEXEC / O_PATH
never take the fidless path); the resolver post-scan completeness (X-search +
mount scan + leaf R/W on the fresh records — the fail-ordering invariant, I-28);
the `P9_NOFID` guards on every wire op reachable from a fidless Spoor; the
`SYS_WSTAT` seam (loud -1, tested); the fallback byte-identity.

---

## 4. Sub-chunk plan + sequencing (user-voted: scripture first, then async-clunk)

1. **This scripture commit** (no code): this doc + ARCH I-38 refinement +
   §25.4 audit-trigger rows + CLAUDE.md rows + NOVEL.md candidate + memory index.
2. **async-clunk** (sub-chunk 1) — the tractable I-10/I-11 win (21%); extend
   `9p_client.tla` (async-clunk cfg) + the focused audit (the #845 ownerless-drain
   surface) + the DIAG23 re-measure (clunk RTs → off the critical path).
3. **page-cache sizing** (task #25) — heap page array + size to the working set;
   the read-miss win (31%) AND the cached-open prerequisite; focused audit + the
   DIAG23 re-measure (lp hit-rate ↑, read RTs ↓).
4. **cached-open** (sub-chunk 3) — the fidless revalidate-at-open (B2); refines
   I-38; the focused audit + the DIAG23 re-measure + the SMP gate + the gofmt
   re-measure (the arc payoff proof, ~4×).

Each sub-chunk lands independently with its own audit + SMP gate + a DIAG23
re-measure; the whole arc closes on a final gofmt cold/warm re-measure vs the ~4×
projection.

---

## 5. Alternatives considered + rejected

- **B1 fully-loose cached-open** — rejected as the v1.0 default (weakens the
  enumerated I-38 globally for a 1-RT/open marginal gain); deferred as a possible
  future opt-in per-mount mode.
- **async-clunk only (defer cached-open)** — rejected as the endpoint (leaves the
  46% open/bind-walk on the table), but IS the sequencing (async-clunk ships
  first).
- **Loom-pipeline the fid lifecycle** — hides the RTT of the mandatory RTs but
  does not eliminate them; ranks below elimination (eliminate an op > hide its
  latency). A residual lever after this arc if the revalidation RTs still bind.
- **A server-side fused open** (a 9P `Topenfd`-style walk+open+read in one RT) —
  would help the *cold* path (uncached) but not the warm re-open redundancy this
  arc targets; a separate future lever.

---

## 6. As-built (2026-07-10)

**async-clunk** landed as designed (`p9_client_clunk_async`, the ownerless
Rclunk drain via the #845 dispatch arm, `dev9p_close`'s normal path). The
`async_clunk_tag_leak` buggy cfg extends `specs/9p_client.tla` (the clean model
needed NO new action — SendClunk already holds the tag until ReceiveOp drains
it, and the spec never modeled a blocking submitter; the buggy action injects
the reply-consumed-but-tag-never-freed leak, caught by TagAndOpAccounting).

**cached-open** landed per §3.3 (the snapshot refinement): `Dev.open_cached` +
`dev9p_open_cached` (hint → forced-wire query → fresh gates → budget →
snapshot → fidless mint) + the stalk pounce-block arm (post-scan + mount
discard + leaf R/W on the FRESH records) + `larder_pages_cover`/`_snapshot`
(pure readers). The wstat-on-fidless seam is DOUBLE-enforced: the dev9p
`cached_open` guard + the session layer's I-11 `fid_bound` send gate
independently refuse the NOFID Tsetattr.

**The metadata-cache re-size (the engagement fix, measured via the DIAG23
funnel):** the first instrumented boot showed 86% of cached-open attempts dying
on the hint's metadata chain (`hchain=1525/1782`) — the attr + dentry caches
were 256 slots (the L1c base-X-check sizing) against the ~800+ distinct leaves
a warm build opens; leaf entries evicted before re-open (the #343/#25
working-set-threshold lesson). Fix: both caches heap-allocated + O(1)
chained-hash + CLOCK (the task-#25 page-array pattern replicated) at 4096
slots. Post-fix funnel (build2-warm): `hchain=10`, `MINTED=396`; open RTs
1634→1317, total RPCs 6888→5781; **build2-warm 645→613 ms and gofmt-warm
785→727 ms — both best-ever**. The residual funnel kill is `hcover` (~1185):
files opened but only PARTIALLY read (cmd/go buildid Preads, importer section
reads) never reach full page coverage — the fallback is the structurally
CORRECT disposition for them (snapshotting a 100 KiB archive to serve a
100-byte Pread would be waste), so this residual is not a defect. `wire=0
fresh=0 budget=0` across every boot: the hint's precision means the forced
query is never wasted and the 8 MiB budget is never touched at this workload.

---

## 7. Cross-links

[[project-warm-floor-decomposition]] (the measurement) ·
[[project-go-build-clean-perf]] (the mission register) ·
[[project-fs-cache-design]] + `docs/LARDER-DESIGN.md` (the Larder this extends) ·
`docs/POUNCE-DESIGN.md` (the Twalkgetattr the revalidation reuses) ·
ARCH §28 I-38 / I-10 / I-11 · `specs/fs_cache.tla` + `specs/9p_client.tla`.

## 8. The dir-fid cache (G2, term-4; 2026-07-13)

The T4-G A/B (docs/chase/LEDGER.md) measured ~3.7k of the S3 window's 6836
wire Twalkgetattr as BIND-FORM walks over FULLY-CACHED chains -- the RPC's
only remaining purpose is minting the server fid -- plus 901 leaf-perm_only
bails that are mostly bind-walks TO the just-mutated dir itself. The dir-fid
cache (the v9fs dentry-fid / Plan 9 mount-driver idiom, adapted to the
Larder's coherence machinery) makes the repeat resolution ZERO wire ops.

### Mechanism

A 64-entry table on `p9_client` (`struct p9_dirfid_cache`, 9p_client.h) parks
walk-fresh (never-opened) DIRECTORY fids keyed by qid.path; ALL policy lives
in dev9p.c:

- **Consume** (`dev9p_walk_attrs`, bind form): when the Larder chain fully
  serves and the leaf is a dir with a parked fid, `p9_client_dirfid_take` REMOVES
  the entry, charges the fid to the walker and the walked Spoor is minted from it -- no RPC. A perm_only leaf
  serves this path (the new `leaf_perm_only` out-param on
  `larder_walk_serve`): the bind consumer reads only mode/uid/gid + the
  immutable qid fields, all fresh under a G3 downgrade; every other caller
  still treats perm_only-leaf as a miss.
- **Donate** (`dev9p_close`): an unopened dir fid on a cacheable client parks
  instead of clunking (dedup + round-robin evict victims are clunked outside
  the leaf lock). The by-name flow -- resolve parent, op, close -- thus
  recycles one fid indefinitely: unlink/rename/mkdir storms resolve 0-RT
  after the first touch.
- Ownership is exclusive at every step (take removes; the closing priv stops
  owning at put) -- one Spoor per live fid, I-11 preserved. Parked fids die
  with the session (no destroy-time wire).

### The stale-fid defense (three layers)

A fid tracks an INODE. The hazard: a parked/checked-out fid for a dir that is
rmdir'd (or replaced, or whose ino a create reuses) names a dead object; a
fresh walk re-resolving the REUSED qid.path must never be served it, and a
poisoned fid must never re-park in a loop.

1. **Drop hooks** (parked fids): `dev9p_create` drops the entry at the
   returned qid (ino reuse -- the L1f-F1 twin); `dev9p_unlink` and the
   rename-REPLACE arm resolve the victim's qid from the cached (parent,name)
   dentry BEFORE the wire op (`larder_dentry_lookup`), drop + clunk the
   parked fid, and invalidate the victim's own attr -- the HARD event that
   arms layer 2.
2. **The donate staleness gate** (checked-out fids): every priv records
   `fid_gen` (the Larder invalidation-gen at its fid's mint or take);
   `dev9p_close` parks only if NO HARD event named the qid since
   (`larder_qid_staled_since` over the G4 ring). Events are kind-tagged
   (`inval_hard[]`): attr_invalidate = HARD (identity death: rmdir/rename
   victims, create-reuse, wstat); the G3 parent downgrade + dentry + page
   events = SOFT -- a by-name op downgrades its own parent on every use, and
   treating that as fid-death would block exactly the recycle the cache
   exists for. The install guard still scans ALL events.
3. **The suspect backstop** (the unknowable residual): if the victim's
   dentry was evicted before the mutation, no event names the qid -- so any
   by-name op ERRORING through a priv latches `fid_suspect`, and the close
   clunks instead of re-parking. A stale fid dies after at most one failed
   cycle; the observable cost is one honest server error (the same
   close-to-open race outcome as a pre-G2 walk that resolved before the
   mutation), never corruption.

### RT accounting (why this is the honest shape)

A CONSUMING op still needs >= 1 RT whatever cache exists: Tlcreate transitions
the passed fid to the new file, Tlopen mode-binds it, and a 0-name Twalk clone
is itself 1 RT -- so creates and opens keep their single fused-wga RT. The
0-RT wins are the NON-consuming by-name ops (unlinkat/renameat operate on the
dirfid by name without transitioning it) and every repeat parent resolution
between them. Consumed-then-opened dirs (readdir) save their bind RT and the
fid dies at close (opened fids are never parked).

Tests (all revert-probed; 2 probe builds -> 5 distinct targeted failures):
dev9p.dirfid_{consume_and_recycle, perm_only_leaf_consume, create_reuse_drop,
rmdir_drop_and_no_stale_repark, suspect_not_reparked}. The co_prime test
helper drains its async Rclunk only when the close actually clunked (a donate
elides it, and a pump with nothing pending latches the single-slot loopback
dead).

## 9. A fid the server still holds is never forgotten (2026-09-28)

The client accepted one leak as the price of a dying thread (#52;
`p9_client_clunk_async` called it "the documented dying-path cost"): a Tclunk
refused because its sender was dying left the fid on the server until the
session ended. The cost is not bounded in practice. The root session ends at
shutdown, and a netd fid is a connection slot. Each instrumented boot of
2026-09-28 paid it three times from one site: gopls kills a `go` child still in
its kernel spawn thunk, and the thunk's clunk of its exec Spoor is refused. The
operator's votes (`dec-2026-09-28-tclunk-closer`) replace the price with closer
threads, Plan 9's `closeproc`.

The rule this section adds: while a session lives, every fid the server holds
is known to the client, and the client clunks it once nobody uses it.

**The hand-off contract.** `p9_client_clunk_async`, `p9_client_clunk_nowait`
and `p9_client_clunk` return `-P9_E_AGAIN` when a Tclunk could not be sent and the session is live.
It means nothing reached the wire, the tag is free, and the fid is still
bound. The caller hands the fid to the closer and returns without waiting
(I-24).
- A caller already dying when it asks is refused before the Tclunk is built,
  so nothing changes.
- A caller that dies while it waits for a tag or for room in the ring has
  built nothing (ARCH 21.13), so its fid is still bound too. Until 2026-12-25
  it had built the Tclunk, which was taken back whole; so was that of a live
  caller whose frame found no memory for its copy.
- A caller no death can pull out of a wait, a kernel thread or the last
  thread's exit close (`exit_close_active`), does not wait for the server at
  all (`dec-2026-10-07-exit-close`, part A; 2026-10-07). dev9p's clunk sends
  through `p9_client_clunk_nowait` for it, which gets the same answer where
  `p9_client_clunk_async` would wait: no tag is free in the op share, or the
  request ring is full. Nothing is built then. The closer's own sends still wait: waiting on its session's server
  is the closer's job.
- A dead session keeps today's answer, `-P9_E_IO`. Its fids died with it.
- The root fid is never clunked by the client: `p9_session_send_clunk` refuses
  it, and the session's transport close releases it on the server.

**The take-back cannot fail.** Only an async submit takes a frame back, in the
lock hold that built it. The fid table holds a slot for every outstanding request that may leave
a fid bound when it ends. A Tclunk keeps the slot of the fid its build unbound
until its reply arrives or it is taken back. A walk that names a new fid
reserves the slot that fid will bind. A new reservation needs a free slot below
its walker's limit (ARCH 21.12 parts 3 and 6: the table grows to
`P9_SESSION_FIDS_MAX`, and the last `P9_FID_RESERVE` are the TCB's), while a
take-back or a walk's bind only turns a reserved slot back into a bound one.
Bound plus reserved never exceeds the slots allocated, so neither a take-back
nor a walk's bind finds the table full or needs memory. This also retires the walk's old capacity race: a peer could
bind the last slot while a walk waited for its Rwalk, and the walk then failed
with `EIO` although the server had bound its fid.

**A walk that finds the table full waits while a reply is owed** (2026-11-25,
ARCH 21.12, `dec-2026-11-25-fid-table`). Reserved slots are freed only when
their replies are read, and only a thread waiting for its own reply reads, so a
walk refused for want of a slot used to fail `EIO` while the Rclunks that would
have freed one sat unread; once the process that had filled the table exited,
nothing read them, and the session refused every walk until reboot. A sync walk
now waits as a sync op waits for a tag (ARCH 21.11 part 3), reading replies,
while any slot is reserved; with every slot bound it fails `ENFILE` at once, and
an async walk returns the retryable `EAGAIN`. Since FT-3 (ARCH 21.12 parts 3 to
7) the table grows before it is full, a walk asks for the kernel's own fids back
before it waits or fails, a fid queued to the closer is waited for as a reserved
slot is, a Proc past its share is refused `EMFILE` before the table is read, and
at the reserve boundary only what is owed to Procs that are not exempt is waited
for. A sync walk reads only while some reservation is on the wire. With none, but a
fid queued to the closer, no reply is owed, so it parks until the closer's push
wakes it (2026-11-30, the FT-2 audit's round 1). A blocking sender reserves a
slot only when its frame goes out in the same step (ARCH 21.13).

**The closer** is a pool of kernel threads, Plan 9's shape, serialized per
session (operator vote 2026-09-29).
- The hand-off queues the fid with a session reference (`p9_attached_ref`),
  in a node from `kmalloc`, which never sleeps, and wakes an idle closer.
- A session with pending closes is served by one closer at a time. The closer
  sends each Tclunk through `p9_client_clunk_async` like any live thread,
  parking on back-pressure if it must, then drops the entry's reference
  outside every lock. The last drop may tear the session down, and that
  teardown may close Spoors and queue again.
- A closer that takes a session's work spawns a spare when no other closer is
  idle. A closer that finds no work retires when another is idle. One idle
  closer is kept, and it reaps the retired ones, since a kernel thread cannot
  free itself.
- A server that never answers holds only its own session's closer. The pool
  has at most one thread per session with pending closes, plus the idle one.
- A session that died while its entry waited refuses the Tclunk with
  `-P9_E_IO`. Its fids died with it, and the entry is dropped quietly.
- If a spare cannot be spawned, the queued sessions wait for a closer to
  finish. Nothing is lost.
- A queued entry is a fid, or a close job (2026-10-07,
  `dec-2026-10-07-exit-close` part C): the rest of a dev9p last reference that
  finds a write-behind run still staged, because a die-pending thread's close
  could not flush it (ARCH 7.9.1), or because the server had no room for it and a
  close with no lock to give up kept it (LARDER-DESIGN 12.6). `Dev.close` itself never flushes, since it can
  fall on any thread. The closer writes the staged run with Twrites,
  waiting as long as the server takes, drops the file's cached attributes and
  pages, sends the Tclunk, and frees the run and its budget charge. A session
  that died meanwhile takes the run with it, as it takes its fids.
- A job may also be queued alone, with no fid (`P9_NOFID`; B-3h, ARCH
  9.6.11): writes that must reach the server before an entry queued after
  them. A die-pending lock holder's release queues the flush of the file's run,
  whichever open has it, then the lock fid's Tclunk, which its death
  refuses too. The closer runs the job and sends no Tclunk for it; a failed
  flush drops the run and latches on the open file. Only a death keeps a run.
  Past the open's last close nobody reads that latch, so whoever loses the run
  then, this job or another open's operation, reports it (`p9_close_job_lost`);
  the job drops the file's cached pages.
- The last close of an open that took a lock, and every close of an exit, that find
  a run of the file queued here queue their unlock behind it and wait until the closer
  is done with both
  (`p9_attached_closes_wait`, which gives up as described below).
- A die-pending thread's last close of a descriptor whose Spoor another
  reference still holds (a map, a Loom op) queues the same kind of job with
  `release_locks` set: the closer flushes, then sends the whole-file unlock
  now, since nothing says when that reference will go, and the fid waits for
  it (B-3h audit round 3, ARCH 9.6.11).

**A flushed request's reply is honoured** (flush(5)). The client flushes a
request only when its owner has died or been interrupted by a note, so
whatever the server did for it belongs to nobody.
- A Tclunk is never flushed. A thread that dies or is interrupted while it
  waits for its Rclunk leaves the Tclunk in flight without an owner, like an
  asynchronous one, and the server clunks the fid.
- A reply that arrives before the Rflush is honoured as though the request had
  not been flushed. A walk's new fid is bound into the slot it reserved and
  handed to the closer. The same holds for a walk whose Tflush could not be
  sent, whose late reply is drained without an owner.
- A Tlopen or a Tlcreate binds no new fid. The fid it opened is the one its
  owner's unwind clunks.
- Stratum's server keeps the other half of the contract: a request that ran
  sends its reply before the Rflush, so the client can honour it.

**An op refused for want of room waits for the closes before it** (vote 214,
2026-12-22). Stratum refuses no request for room before every Tclunk sent
earlier on its connection has ended (its CF2-I9). A close a closer still holds
has not been sent, so that rule cannot cover it: a program that waited for its
child could be refused the room the child's unlinked file was about to give
back. The client keeps the other half, as a walk that finds the table full waits
for a fid queued to the closer.
- The session counts the entries handed to its closer and the entries the closer
  is done with, in order. An op that can need room notes, before it is sent, the
  newest entry still owed: two reads of a counter. When the server answers
  ENOSPC and an entry was owed, the op waits until the closer is done with that
  entry and is sent once more. The second answer stands. An op refused with
  nothing owed is answered as before.
- The ops are Twrite, Tlcreate, Tmkdir, Tlopen, Trenameat, Tunlinkat, Tsetattr
  and Tfsync. A Tsetattr of several things may have set the first of them when
  it is refused, so it is never sent twice: it waits before its one try, as
  Stratum's own handling of it does.
- The wait holds no tag, no frame and no lock. A write-behind flush gives up its
  place as the file's one flusher for the wait and keeps the run staged, because
  an entry it waits for may be a job that flushes the same open file, and that
  job waits for the place.
- A kill or a caught note ends the wait: the op answers `EIO` or `EINTR`, and
  nothing of it was applied.
- A closer never waits here. What was queued before its entry has been sent, and
  what is behind it only that closer can send.
- A Loom op has no thread to wait. It completes with `-EAGAIN`, which a ring
  already gets for an op its session had no room to send (LOOM.md 8.3), and its
  submitter sends it again.
- Nothing is ordered between sessions. EDQUOT stands as it is: Stratum orders
  only what it refuses with ENOSPC.

**What a refusal line means now.** `9p: close: clunk of fid N refused` prints
only when the session is still live after the hand-off failed: the node could
not be allocated, or the fid's Spoor holds no session reference to hand over
(a test-only attach). That is a real leak. `tools/test.sh` fails on the line,
as it fails on `poll: FAILSAFE`.

**Invariants.** I-10: a take-back frees a tag the server never saw. I-11: a
take-back restores exactly the binding the build removed, and `9p_client.tla`
has no step for a send that never happened, so a take-back is a stutter. The
slot a walk reserves is that model's walk itself (a number is taken at the send;
mkdir's is taken before its Tmkdir, for the walk that follows, and nobody else is
handed it meanwhile), and a flush is its abandon and its Rflush; the capacity is `fid_table.tla`'s
(ARCH 21.12). A late reply that binds is its ordinary Rwalk step. I-24: the
dying thread's hand-off never blocks. The closer adds one liveness assumption,
that a closer runs, which `net_poll_teardown.tla` states as a `CloserSend`
step under weak fairness.
