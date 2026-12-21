# The Vault Schema

**Status: ACCEPTED (user signoff 2026-07-31) — BINDING as of commit 0 on
`vault/bootstrap`. The two amendments the workflow drafting forced
(vault/meta/workflow.md §6.1 the-repo-root-is-the-Obsidian-root; §6.2
change-notes-carry-edges-not-prose) are folded in below (§4, §5.1 inv, §5.2
chg). The vault this defines supersedes `docs/REFERENCE.md` +
`docs/reference/NN-*.md` per the migration plan (§10); the authority chain is
re-declared: spec > vault > code > user-facing docs.**

Working name: "the vault" (Obsidian's own term). Thematic candidates still
held for a naming vote, per the naming discipline: **Syntype** (the type
series — the full set of specimens beyond the holotype that together document
the taxon; sits naturally beside the existing `holotype-reviewer`) or
**Midden** (the stratified accumulation deposit read to reconstruct a
system's history). Neither is baked into any path; a later rename is an
`aliases:` exercise, not a migration.

---

## 1. Purpose

One structurally-clean knowledge graph that is simultaneously:

1. **The technical reference** (replacing `docs/reference/`) — the as-is truth
   about every subsystem, deep enough that a maintainer needs no re-derivation.
2. **The priming surface for agents** — a task names a surface; the surface's
   dossier + its invariants, hazards, and open seams are one hop away.
3. **The history and reasoning record** — for any node in the truth graph, its
   incoming change-links, walked chronologically, explain how and why it became
   what it is, with commits carrying full detail.
4. **The generator of every formerly hand-maintained table** — the audit-trigger
   table, do-not-re-report preambles, the §28 invariant matrix, the seam
   registry, the roadmap. These become materialized views over note fields.

## 2. The constitution (editorial rules; binding)

R1. **One home per fact.** Everywhere else is a `[[link]]` or a transclusion
    (`![[note#Section]]`). The tell: if you are about to restate, you are about
    to fork. (This retires the "the AUTHORITATIVE copy is the ARCH §25.4 row"
    pattern — the dossier IS the copy.)

R2. **The Present plane is present-tense only.** No archaeology in truth notes.
    Provenance is expressed as links (incoming `touched` edges), never as
    narrative ("R1 found F1 [P1]…" prose is Record-plane content).

R3. **The Record plane is append-only.** A Record note's body freezes when it
    lands. Corrections are new notes with `supersedes`. The only permitted
    later edits are the designated closure fields (§5.3), and only alongside a
    change note that links them.
    A merge that takes the other side's note as it stands there edits nothing;
    a third text does.

R4. **Citations by symbol and test name, not file:line.** `file:line` rots;
    symbols and test names survive refactors and stay greppable. Line numbers
    are permitted only in Record notes, where they are frozen-in-time correct.

    **Two distinct failure modes, and the second is worse.** *Rot* is a line
    number that drifts within one history — annoying, and at least plausibly
    noticed. *Crossing* is a line number read on a different branch, where the
    two trees are different coordinate systems that merely share a filename: the
    citation is not stale, it is **wrong on arrival**, and it resolves silently
    to unrelated code that the reader then reasons about with full confidence.
    Measured 2026-08-16: a cross-worktree citation at line 1350 of a file that is
    1300 lines here and 1530 lines there. It failed loudly only because it landed
    past end-of-file; a hundred lines either way and it would have returned
    something plausible. Symbols answer "not on your branch" instead of
    answering wrongly.

    The Record-note exemption is therefore narrower than it reads: a frozen line
    number is correct *for the branch it was written on*, which is the vault's
    branch. It carries no guarantee for a reader on another one.

    **This deliberately differs from the reference-doc discipline in
    `CLAUDE.md`, which mandates file:line** — and the difference is the reading
    context, not a disagreement about precision. A reference document ships
    beside the tree it describes and is read against that tree, where a line
    number is checkable and its rot is the maintenance cost of the doc-per-PR
    rule. A vault note is read across branches and long after its commit, where
    the same string has no checkable referent. Same citation, different truth
    value depending on which side reads it, so the two disciplines are both
    right for their own audience.

R5. **Every gate/verification claim carries `blind-to`.** A gate note must
    state what it structurally cannot catch (the
    assertion-satisfiable-by-a-broken-system lesson). A verification claim
    without a stated blind spot is incomplete.

R6. **Every ABI note enumerates its `mirrors`**, and where the ABI is a
    fixed STRING the set is DERIVED rather than trusted: declare
    `literals` + `literal-scan` (+ `literal-mentions` for matches judged
    comment-only) and quaestor diffs the tree's hit set against the
    declaration in both directions, failing on an undeclared matcher, on
    a declared mirror that matches nothing, and on an empty hit set. The
    same check runs inside `quaestor owner`, so it fires at the change
    site rather than only where the note lives. A change touching an ABI must
    check off the full mirror set in its change note (`mirrors-checked`). This
    is the `t_stat` lesson made structural: a per-mirror assert verifies only
    that mirror; only the enumerated set verifies the family.

R7. **Skeletal is honest; fake-rich is the sin.** Backfilled Record notes may
    be `depth: skeletal` (dates, one-liners, SHAs, links — an index into git).
    A skeletal note presenting as rich narrative is a schema violation.

R8. **No Obsidian-only load-bearing content.** Wikilinks + YAML frontmatter
    only (both plain text). Views are *materialized* into committed markdown by
    the linter/renderer (§8), so grep and non-Obsidian agents see everything.
    Dataview/graph/canvas are conveniences, never the sole home of a fact.

R9. **The auto-loaded layer stays thin.** `CLAUDE.md` + `MEMORY.md` carry
    mission, binding disciplines, and pointer one-liners ("audit-bearing —
    read `[[sub-kernel-ninep-client]]` before touching"). They never carry
    vault content inline.

R10. **Working state stays out.** Session scratch (`project_next_session`,
    handoff pointers) never enters the vault. The single `dashboard` note is
    generated from arc/seam status, not hand-written.

## 3. Identity

- **ID = filename** (sans `.md`), kebab-case, type-prefixed, stable forever.
  Renames happen via `aliases`, never by changing the ID.
- Record-plane IDs embed the date for natural ordering.

| Prefix | Type | Example |
|---|---|---|
| `moc-` | map of content / hub | `moc-kernel-memory` |
| `sub-` | subsystem dossier | `sub-kernel-ninep-client` |
| `inv-` | invariant | `inv-i9` |
| `spec-` | TLA+ spec module | `spec-9p-client` |
| `abi-` | boundary surface | `abi-t-stat` |
| `lock-` | lock | `lock-9p-client-c-lock` |
| `lin-` | bug lineage | `lin-death-path` |
| `haz-` | hazard class | `haz-single-waiter-rendez` |
| `gls-` | glossary term | `gls-spoor` |
| `gate-` | test/verification asset | `gate-smp` |
| `seam-` | open debt / deferred item | `seam-350-async-eagain` |
| `msr-` | measurement series | `msr-gofmt-warm` |
| `arc-` | development arc | `arc-weft` |
| `chg-` | change (landed chunk) | `chg-2026-07-13-375-spill` |
| `adt-` | audit round | `adt-2026-07-13-375-r1` |
| `fnd-` | finding | `fnd-841-r2-f6` |
| `dec-` | decision (ADR) | `dec-2026-06-20-weft-delivery` |
| `wkf-` | workflow / procedure | `wkf-audit-round` |
| `view-` | materialized view | `view-audit-triggers` |

Common frontmatter on every note:

```yaml
id: <string == filename>
type: <one of the table above>
title: <human title>
aliases: []          # thematic + legacy names; migration adds old doc paths
created: <YYYY-MM-DD>
updated: <YYYY-MM-DD>   # Present plane only; forbidden on Record plane
```

## 4. Planes and layout

Two mutability regimes. **Present** (edited in place, present-tense):
taxonomy + dossiers, invariants, specs, ABIs, locks, lineages, hazards,
glossary, gates, seams, measurements, workflows, MOCs, views. **Record**
(append-only): arcs, changes, audit rounds, findings, decisions.

```
vault/
  home.md                     # the single entry MOC
  dashboard.md                # generated: arc status + open-seam counts
  system/                     # taxonomy spine; dossiers live at their node
    kernel/{boot,memory,execution,scheduling,entry,namespace,ninep,srv,
            ipc-wake,devices,async,console-gfx,security,introspection}/
    userspace/{runtime,boot-chain,shell-tui,services,ports}/
    boundary/{syscall-abi,ninep-wire,registries,exec-contract,pouch-seam}/
    substrate/                # QEMU TCG/HVF, GIC, bare-metal, builders, harness
    stratum/                  # sibling-system integration surface
  invariants/  specs/  locks/  lineages/  hazards/  glossary/  gates/
  seams/  measurements/
  record/
    arcs/  changes/  audits/  findings/  decisions/
  workflows/
  views/                      # generated; committed; greppable
  meta/                       # this schema, the linter, templates
```

**The Obsidian root is the REPO root** (amendment §6.1, folded): the vault
must wikilink and transclude out-of-vault scripture — ARCH §28, the design
docs — and Obsidian only links within its root. `.obsidian/` is gitignored;
`build/` and friends are excluded in-app; `vault/` is the notes tree. Code
citations remain symbolic (R4), so no file-links into code exist either way.
Consequence for invariants: the `inv-*` **Statement is the single home of the
invariant text**; ARCH §28 keeps the table of numbers + one-liners + links —
scripture owns the *set*, the vault owns the *text*. Same split for §25.4:
the trigger table survives as the registry, its prose lives in dossiers.

## 5. Type catalog

Fields marked ● are required. Every type also carries the common frontmatter.

### 5.1 Present plane — taxonomy

**`moc`** — interior taxonomy node / hub. Fields: `parent`●. Body: scope
paragraph, curated child list, links to the cross-cutting nodes that most
concern this domain. MOCs contain no facts (R1) — only orientation.

**`sub`** (subsystem dossier) — the deep note; the unit of audit scoping and
agent priming. Components nest via `parent` (e.g. `sub-kernel-memory-buddy`
under `moc-kernel-memory`); one type, arbitrary depth.

```yaml
parent: moc-kernel-ninep          # ●
code: [kernel/9p_client.c, kernel/9p_session.c, ...]   # ● paths/globs
audit: hard | light | none        # ● drives view-audit-triggers
guarded-by: [inv-i9, inv-i10, inv-i11]                 # ●
validated-by: [spec-9p-client, gate-smp, ...]          # ●
locks: [lock-9p-client-c-lock, ...]
hazards: [haz-single-waiter-rendez, ...]
abis: [abi-9p-wire-extensions, ...]
design: [docs/STALK-DESIGN.md, ...]   # standing design scripture, if any
```

Body sections, in order (a dossier missing one states why in place):
**Purpose** · **Contract** (public API, symbol-cited) · **Mechanism** ·
**Data structures** · **Concurrency** (locks held, order edges, wait/wake
protocol, sleep/death interaction) · **Invariants enforced** (transclusions of
`![[inv-*#Statement]]` + enforcement-site symbols) · **Error paths** ·
**Performance** · **Prosecution** (what an auditor attacks here — absorbs the
CLAUDE.md/ARCH §25.4 row content; the single home per R1) · **Seams** (links
to open `seam-*`) · **Caveats** · **Provenance** (generated: incoming `touched`
links, newest first — never hand-written narrative, per R2).

**`inv`** — one per §28 invariant. Fields: `number`● (`I-9`),
`guards`● (sub ids), `validated-by`● (spec/gate ids or `prose`),
`strength`● (`spec|test|prose`). Body: **Statement** (the single-homed text —
everything else transcludes it), **Enforcement** (sites by symbol),
**Validation** (what pins it and `blind-to` of that pinning). Editing the
Statement is audit-bearing and requires a linking change note. Per §4/§6.1:
the Statement is the invariant text's SINGLE home — ARCH §28 carries only
the number + a one-liner + the link.

**`spec`** — one per TLA+ module (the `.tla` stays in `specs/`; this is its
dossier). Fields: `models`● (sub ids), `pins`● (inv ids), `cfgs`● (list:
name + `clean|buggy` + what the buggy cfg is a counterexample OF),
`gate`● (when a re-run is mandatory). Body: abstraction boundary (what is
deliberately beneath the model), action↔site map (absorbs `SPEC-TO-CODE.md`
for this module).

**`abi`** — boundary surfaces: syscalls (one note each), wire ops, pinned
structs, registries (errno, note names, qid bits, rights/caps/perm bits),
contracts (exec/auxv, pouch seam). Fields: `kind`●
(`syscall|wire|struct|registry|contract`), `stability`●
(`frozen|append-only|internal`), `pinned-by`● (static_asserts/tests, by
symbol), `mirrors`● (every lockstep copy, by repo + symbol — may be `[]` but
must be present and is lint-checked against R6). Body: layout/semantics ·
**Change protocol** (exactly what a change requires, e.g. "append-only; bump
asserts across all N mirrors in one commit").

**`lock`** — fields: `kind`● (`spin|spin-irqsave|leaf|…`),
`orders-before` (lock ids), `guards`● (what state). Body: acquisition
contexts, sleep-legality, the discipline. `view-lock-order` renders the global
DAG from `orders-before`.

**`lin`** — a named bug lineage (the death path, the 9P-client saga). Fields:
`surfaces`● (sub ids), `members`● (ordered fnd/chg ids; append-mostly). Body:
the saga in brief + the standing lesson it teaches.

**`haz`** — a recurring failure class (absorbs `feedback_*.md` lessons + the
playbook classes). Fields: `applies-to`● (sub ids or `global`),
`instances` (fnd ids). Body: the failure shape · the tell · the countermeasure.

**`gls`** — glossary. Fields: `refers-to` (ids). Body: definition + naming
rationale (the thematic-naming record lives here).

**`gate`** — a test/verification asset (the SMP gate, LS-CI, per-boot probes,
suites, the spec gate). Fields: `proves`●, `blind-to`● (R5 — e.g. LS-CI runs
TCG, so HVF-only behavior is invisible to it), `invocation`●. Body: method,
classification rules, history of what it has and has not caught.

**`seam`** — present-tense debt: v1.x seams, owed follow-ups, deferred
findings. Fields: `status`● (`open|closed`), `surface`● (sub ids),
`opened-by`● (chg/fnd id), `tracker` (task #), `closed-by` (chg id; set at
close). Body: what is owed · what closes it · the risk while open. Seams are
Present-plane (debt is a fact about the system now); a closed seam remains as
record with `status: closed`.

**`msr`** — a measurement series (the go-build oracle, gofmt baselines, HVF
idle). Fields: `metric`●, `unit`●. Body: method + caveats + an append-only
table `| date | value | chg |` where each row links the change that moved it.

**`wkf`** — procedures (audit round, checkpoint contract, gate discipline —
CLAUDE.md's process content relocated). Ordinary Present-plane notes.

### 5.2 Record plane

**`arc`** — fields: `status`● (`active|complete|abandoned`), `design` (doc
links / dec ids), `chunks`● (ordered chg ids; grows while active),
`follow-ons` (seam ids). Body: goal · outcome · close summary. Mutable while
`active`; frozen at close except `follow-ons` closures.

**`chg`** — one per landed chunk/PR; the atom of history.

```yaml
date: 2026-07-13                  # ●
arc: arc-go-build                 # ●
commits: [<sha>, ...]             # ●
touched: [sub-kernel-ninep-client, abi-9p-wire-extensions]   # ● Present ids
established: []                   # Present ids this chg created
closed: [fnd-375-r1-f1]           # findings fixed
opened: [seam-52-tag-slot-leak]   # seams opened
mirrors-checked: []               # ● when `touched` includes an abi with mirrors
depth: rich | skeletal            # ● (R7; backfill is usually skeletal)
supersedes: <chg id>              # corrections only
```

Body (amendment §6.2, folded): the note's unique value is its **edges** and
its linkability — the COMMIT MESSAGE remains the prose home (full
What/Why/Alternatives live there, per the existing commit discipline; a chg
that restates them is an R1 violation). Default body = one-paragraph
synthesis + the SHA links. `depth: rich` is reserved for chunks whose
reasoning genuinely exceeds a commit message (multi-commit sagas, diagrams)
and then carries **What** · **Why** · **Alternatives rejected** ·
**Verification** in full. Immutable once landed (R3; the `commits:`
SHA-fixup is the one designated closure-field exception, §5.3).

**`adt`** — one per audit round. Fields: `date`●, `scope`● (sub ids),
`reviewer`● (`fable|opus|self`), `model-start`●, `model-end`●, `verdict`●
(`clean|dirty`), `counts`● (`{p0,p1,p2,p3}`), `findings`● (fnd ids),
`round-of` (chg/arc id), `prior-round` (adt id). Body: scope summary ·
convergence narrative. A `model-start != model-end` mismatch is recorded here,
per the reviewer discipline.

**`fnd`** — one per finding; the crown jewels. Body prosecution chain freezes;
closure fields may flip later (R3), only via a linking chg.

```yaml
round: adt-2026-06-21-weft7-r1    # ●
severity: P0|P1|P2|P3             # ●
status: fixed|deferred|documented|withdrawn    # ● (closure field)
surface: [sub-kernel-ninep-client]             # ●
threatens: [inv-i9]               # ●
hazard: haz-single-waiter-rendez  # when it instantiates a known class
fixed-by: chg-...                 # closure field
regression: 9p_client.send_backpressure_multi_waiter   # test name, or a seam id if owed
```

Body: **Prosecution** (the chain, frozen verbatim) · **Disposition** (the
rationale; for `withdrawn`, mandatory — silent drops are forbidden).

**`dec`** — one per surfaced fork (ADR). Fields: `date`●, `status`●
(`standing|superseded`), `decided-by`● (`user-vote|autonomous|
research-collapsed`), `affects`● (ids), `superseded-by` (closure field).
Body: **Fork** · **Research** (heritage / SOTA / verified tree facts, per the
research-first pattern) · **Options** (each with consequences) · **The call** ·
**Rationale**. Outcomes are NOT appended here — later chg notes link back, and
backlinks carry the consequence trail.

### 5.3 Closure fields (the only Record-plane mutability)

`fnd.status`, `fnd.fixed-by`, `fnd.regression`, `fnd.seam`, `seam.status`,
`seam.closed-by`, `dec.superseded-by`, `dec.status`, `arc.status` — each may
change only in a commit that also lands the chg note effecting the closure,
and the linter verifies the chg links back (§8). Two mechanical exceptions
that need no linking chg: `chg.commits` (the `*(pending)*` -> SHA hash-fixup
is the chg referencing itself) and an ACTIVE arc's `chunks`/`follow-ons`/
`exit-criteria` growth (an arc freezes at `status: complete|abandoned`).

## 6. Edge vocabulary

All edges are frontmatter fields (queryable) and may be repeated as inline
wikilinks in prose. Inverses are backlinks — never stored redundantly (R1).

| Field | From → To | Meaning |
|---|---|---|
| `parent` | moc/sub → moc | taxonomy spine |
| `guarded-by` / `guards` | sub ↔ inv | invariant binds surface |
| `validated-by` | sub/inv → spec/gate | what pins it |
| `models` / `pins` | spec → sub / inv | abstraction coverage |
| `touched` | chg → Present ids | the provenance edge (drives dossier Provenance) |
| `established` | chg → Present ids | node creation |
| `closed` / `fixed-by` | chg ↔ fnd | finding closure |
| `opened` / `opened-by` | chg/fnd ↔ seam | debt lifecycle |
| `threatens` | fnd → inv | what the bug attacked |
| `hazard` / `instances` | fnd ↔ haz | class membership |
| `decided-by` / `affects` | sub/abi ↔ dec | design provenance |
| `supersedes` / `superseded-by` | chg/dec ↔ chg/dec | correction chain |
| `orders-before` | lock → lock | the lock-order DAG |
| `mirrors` | abi → external symbols | the lockstep set (R6) |
| `surfaces` / `members` | lin ↔ sub, fnd/chg | lineage membership |

## 7. Views (generated, committed, greppable)

Each `view-*.md` note declares its query in frontmatter; the renderer (§8)
materializes results into the note body between markers. Committed output means
grep, GitHub, and non-Obsidian agents all see current tables.

| View | Definition | Replaces |
|---|---|---|
| `view-audit-triggers` | subs where `audit: hard`, with each dossier's Prosecution one-liner | the CLAUDE.md trigger table + ARCH §25.4 twin |
| `view-closed-<surface>` | fnd where `surface` ∋ X and `status != deferred` | `memory/audit_*_closed_list.md` preambles — generated per prosecutor spawn |
| `view-seams` | seam where `status: open`, grouped by surface, with tracker # | scattered "recorded seam" prose; the debt inbox |
| `view-invariants` | inv × (`number`, `guards`, `validated-by`, `strength`) | the §28 condensed table (structurally cannot drift to phantom specs) |
| `view-heatmap` | fnd count per surface per quarter | "most bug-prone lineage" as a measured claim |
| `view-roadmap` | arcs by `status` with chunk progress | phase-status landed-chunk tables |
| `view-lock-order` | topological render of `orders-before` | the prose lock-order rules |
| `view-mirrors` | abi × `mirrors`, flagging chgs that touched an abi without `mirrors-checked` | ad-hoc mirror sweeps |
| `dashboard` | arc status + open-seam counts + last N chgs | `project_active.md`'s status half |

## 8. Enforcement: quaestor

`vault/meta/quaestor/` — a Go binary (stdlib-only, no Obsidian dependency),
the vault's registrar and the **one schema authority**. It grew from the
commit-0 `lint.py` and replaced it after a 15/15 parity gate (identical
verdicts over the full corpus AND identical failures under every
sabotage-probe class — dangling edge, stale view, dropped dossier section,
unterminated flow list, deferred-without-seam, Record body edit,
non-closure field, closure-without-linking-chg, plus the allowed cases);
the probe classes live on as its committed `go test` suite
(`lint_test.go`), and the frontmatter grammar's exact behaviors are pinned
in `front_test.go`. Never introduce a second implementation of any check
in this section (the R6 mirror-drift hazard applied to the schema itself),
and never swap the frontmatter parser for a real YAML library: **the
restricted subset is schema law** — scalars, single-line `[a, b]` flow
lists, block `- item` lists, flow maps kept raw (presence-only); a
multi-line flow list fails loudly rather than parsing, and so does a key
repeated within one block (a YAML reader keeps one of the values without a
word, so an older `updated:` could win).

Subcommands: `lint` (below; the hook runs `quaestor lint --staged`),
`render` (rewrite generated view bodies), `closed <sub-id>` (the
do-not-re-report preamble), `new` (typed note factory from
`vault/meta/templates/`), `query` (fnd/seam by surface + status),
`backlinks` (incoming edges + wikilinks), `close` (closure-field flip on a
Record note, refusing everything else by construction), `id` (shape +
collision check), `owner` (below), `stale` (below), `serve` (the MCP layer:
newline-delimited JSON-RPC over stdio exposing the same operations as
tools; wired via `.mcp.json`).

`quaestor owner <path>` is the per-surface cutover test: does the vault
already carry this surface, so an edit belongs in its dossier? Exit 0 says
go to the vault -- or that no dossier is owed at all (below); 1 says a NEW
dossier is owed, authored under `vault/system/` by whoever touched the surface
(`docs/reference` has been frozen since 2026-09-06, and the vault agent that
"file the sweep" once meant was retired 2026-09-15; the directive said both
until 2026-09-23). It exists because the cutover rule is only worth adopting if
the test is one command — "grep the vault for the path" gets two conventions
wrong, and both wrong answers are confident.

Two verdicts say **no dossier is owed**, and both are the coverage view's own
rules, called rather than restated, so the command and the view cannot disagree
about what is owed: **HARNESS** (`isHarness` -- a `usr/*-test`, `-probe`,
`-smoke`, `-bench` or `-torture` program, or one of a named few, which exercises
the system rather than being part of it) and **OUTSIDE THE CODE CENSUS** (not
matched by `srcRe`: a `tools/` script, the vault's own tooling). Before
2026-09-23 both answered UNOWNED with "write the reference doc", and a session
queued a dossier for seven `u-*` probes on that word. A dossier may still claim
a harness program -- as its surface's device witness -- and then the answer is
OWNED.

It reports **two** verdicts and they are not the same question:

- **owned** — a `sub` dossier names this exact path in `code:`. The strict
  fact the coverage ledger counts, arrived at after the first ledger rotted
  by letting prose mention count. This command must never widen it.
- **covered** — the vault carries the surface by any route, which is what
  the decision actually turns on. The exit status follows this one.

**Two** routes make a path covered but not owned, and both mean a *dossier*
describes the surface under a different path: the `kernel/foo.{c,h}` house
convention, where the `.c` sits in `kernel/` and the `.h` in
`kernel/include/thylacine/` (7 headers — every one of them answered UNOWNED
before the twin arm existed); and a directory claim covering files beneath
it.

A third signal is reported and is deliberately **not** a route to covered:
a non-`sub` note naming the file in a frontmatter field other than `code:`.
Both live instances are `abi` registries — `abi-errno` pins `errno.h`'s
values, `abi-boot-banner` pins `extinction.c`'s strings — and a registry
pin means the file is *spoken for*, not that the surface is *described*.
The question the exit status answers is "will the prose I am about to write
end up somewhere a future reader finds it?", and a value registry cannot
hold a description of a mechanism. Counting it as coverage sent an author
to the vault to write something the vault could not hold: the mirror image
of the false unowned, opened by defending the other direction too hard.
Found at the doc step by the consumer, not by the author. The lead is still
printed loudly beside the write-the-reference-doc verdict, because an errno
addition genuinely does need `abi-errno` updated too.

The failure mode that governs the design is a **false unowned** — it
re-opens the two-sources-of-truth divergence the cutover exists to close,
silently, because both documents look fine afterwards. So an uncovered
answer never stops at "no": it names the twin, the neighbours in the same
directory and how many of them are swept. Two consequences were learned by
getting them wrong: whether a twin EXISTS is reported separately from
whether it is owned (the first version announced "twin kernel/errno.c is
unowned too" about a file that has never existed — the phantom-path class
this tooling was built to catch, committed by the tooling), and the closing
directive is conditional on the lead above it (it printed "no dossier, write
the reference doc" directly under "the twin is owned by sub-kernel-caps").

`quaestor stale` answers the question the coverage ledger says it cannot:
not "does every file have an owner" but "does a dossier that owned a file
still describe it". A dossier states both halves itself — `code:` names
the files, `updated:` dates the reading — so the check is a comparison,
churn-ordered because a list of forty-five without magnitude is an alarm
rather than a work order.

Two properties are load-bearing, and both were learned by getting them
wrong:

- **A change is dated by when it ARRIVED on this branch, not by when it
  was authored** (`git log --first-parent`). The two differ exactly when a
  long-lived branch merges, which is when staleness happens in bulk: the
  resolver gates authored 2026-07-30 arrived 2026-08-05, and the dossier
  written 2026-08-01 sat inside the gap, looking newer than a change it
  could not have seen.
- **Same-day is its own verdict**, neither current nor stale. `updated:`
  is a date and a commit is a timestamp, so the question is genuinely
  unanswerable there; forcing it either way would hide real staleness or
  cry wolf on every sweep.

It is a WARN in `lint`, never a FAIL — staleness is a property of the
world moving rather than of the commit in hand, and a gate that refused
the merge commit *recording* the fact would be switched off.

`quaestor dossier-gate` is the **code→dossier reminder**, and the mirror
image of the audit:hard advisory in `lint --staged` (check 3 below): there a
staged *chg* that touches an `audit: hard` dossier warns when the dossier is
not co-staged; here staged *code* owned by a dossier reminds you the dossier
may be owed an update. It is **tiered** (operator-ratified 2026-09-06): a
staged source file (`kernel|arch|mm|usr/…​.{c,h,S,rs}`, plus the `.c`/`.h`
twin — editing either half touches the one surface the dossier describes)
owned by an `audit: hard` `sub` dossier **blocks** the commit; any other
owner **warns**. The one escape is a `No-dossier-change: <why>` git trailer,
with a non-empty reason required — a bare key is a silent off-switch, the
opposite of a reliable reminder. The same field on a staged chg is honoured
too, so the vault track reaches the escape identically.

It runs from a `commit-msg` hook, not `pre-commit`, and the placement is
load-bearing. The escape that serves every track is the trailer, and only
the commit message carries it — the code tracks (main, aux) write no vault
chg notes and, per the cutover rule in `CLAUDE.md`, ring the vault for owned
prose rather than co-staging it in a kernel commit, so a chg-field-only
escape would leave them blocked with no clean way through. `pre-commit` runs
before any message exists; only `commit-msg` sees it. The hook **fails open**
on every infra shortfall — the opposite of `lint`'s fail-closed — because a
reminder that blocked on infra would be worse than a missed one, and
`pre-commit` is the authoritative infra gate (it runs first and refuses an empty
registry or a broken build). Three fail-open cases are load-bearing, and two of
them were learned by getting them wrong. (1) An empty registry: `dossier-gate`
returns clean. (2) A **behind-main worktree** whose checked-out quaestor predates the
feature: the hook builds quaestor from the *committing worktree's* source, and an
older source has no `dossier-gate` subcommand — it hits quaestor's usage arm and
exits 2, which if `exec`'d would BRICK the commit (fail-*closed*, the exact
opposite of intent). So the hook no-ops when the worktree lacks
`vault/meta/quaestor/dossier_gate.go` (the feature's own source, checked before
any `go` run so a behind worktree pays nothing), with an `exit 2` tolerance as
defense-in-depth for a half-merged tree. The gate activates for a worktree only
once it carries the feature — correct, since a worktree is gated by its own
tooling version. (3) A **merge in progress** (`MERGE_HEAD` present and
resolving): a merge integrates already-committed, already-gated commits — it is
not a new authored change to the code it brings in — so `dossierGate` returns
clean. Without it, every merge that pulls in `audit: hard` code (a code track
merging `origin/main`, say) would block, and a track that cannot `--no-verify`
(aux is classifier-blocked from it) would be stuck with no clean way through —
the R6 merge-blindspot class reappearing in the reminder. The skip lives in
`dossier_gate.go` (`mergeInProgress`, matching `git rev-parse -q --verify
MERGE_HEAD`) so it is tested and survives a hook reinstall; the `commit-msg`
hook carries the same check so it never even spawns `go run` on a merge.
`--no-verify` skips both hooks and is the sanctioned emergency
bypass; the gate does not try to defeat it.

`quaestor lint` checks:

1. `id` == filename; `type` valid; required fields present per §5; enums valid.
2. No dangling `[[links]]` or unknown ids in edge fields.
3. Record-plane immutability (`--staged`): a modified `record/**` file older
   than the commit fails unless the only changed keys are §5.3 closure fields
   AND a chg note in the same commit links it.
4. `updated` forbidden on Record plane; required-fresh on Present-plane edits.
5. R6: a chg whose `touched` includes an abi with non-empty `mirrors` must
   carry `mirrors-checked` covering the set.
6. Dossier section completeness (§5.1 order, or an explicit waiver line).
7. View bodies match their queries (re-render and diff — a stale committed
   view fails the commit).
8. Citation style: `file:line` patterns outside `record/` are flagged (R4).
9. Code→dossier reminder (`dossier-gate`, the `commit-msg` hook): staged source
   owned by an `audit: hard` dossier fails unless the dossier is co-staged or a
   `No-dossier-change: <why>` trailer is present; other owners warn (above).

Notes live under `vault/` excluding `vault/meta/` (prose + machinery) and
`vault/journal/` — the operator's Obsidian scratch (daily notes, canvases,
whiteboards; never load-bearing per R8; git-ignored).

Quaestor is the schema's teeth; without it this document is aspiration.

## 9. Worked examples (abbreviated but real)

### 9.1 `invariants/inv-i9.md`

```yaml
---
id: inv-i9
type: inv
title: "I-9 — no wakeup lost between cond-check and sleep"
number: I-9
guards: [sub-kernel-execution-sched, sub-kernel-ipc-wake-poll,
         sub-kernel-ipc-wake-pipe, sub-kernel-devices-cons,
         sub-kernel-ninep-dev9p-poll, sub-kernel-execution-torpor,
         sub-kernel-ninep-client, sub-kernel-async-weft]
validated-by: [spec-scheduler, spec-poll, spec-cons-poll, spec-net-poll,
               spec-weft-readiness, spec-tsleep, spec-death-wake,
               spec-reader-frame]
strength: spec
---
## Statement
No wakeup is lost between a sleeper's condition check and its sleep. This
includes the death-wake generalization (register-then-observe under the
per-Thread `wait_lock`), the terminate-`interrupt` extension, and the
elected 9P reader's recv, which unwinds at any byte while the client keeps the
partial frame.

## Enforcement
`sleep`/`tsleep` (register-then-observe contract) · `torpor_wait` (lock-order
serialized) · `poll_waiter_list` discipline · `do_reader_recv_frame`
(the partial frame kept) · …

## Validation
Eight spec modules (above); the torpor leg is prose-validated —
**blind-to:** the specs model protocol shape, not memory-ordering of the
lock-free fast paths, which rest on the documented atomics contracts.
```

### 9.2 `record/findings/fnd-841-r2-f6.md`

```yaml
---
id: fnd-841-r2-f6
type: fnd
title: "Reader-role loss strands survivors on hand-off-target death"
round: adt-841-r2
severity: P1
status: fixed
surface: [sub-kernel-ninep-client]
threatens: [inv-i9]
hazard: haz-death-path-wake
fixed-by: chg-841-close
regression: seam-841-mi-harness   # deterministic harness owed; carried as seam
---
## Prosecution
The elected reader hands the role to a waiter whose Proc dies before assuming
it; no re-election path exists on the DIED branch; every survivor with an
in-flight op parks forever on a stream nobody reads.

## Disposition
Fixed: re-hand-off on the DIED path, `be_reader`-gated. Deterministic coverage
requires the cross-Proc multi-in-flight SMP harness — tracked as the linked
seam rather than claimed.
```

### 9.3 `system/boundary/registries/abi-t-stat.md`

```yaml
---
id: abi-t-stat
type: abi
title: "struct t_stat — the native stat ABI (88 bytes)"
kind: struct
stability: append-only
pinned-by: ["_Static_asserts on every field offset (kernel syscall.h)",
            "spoor.stat_native_stamps_devno"]
mirrors:
  - "usr/lib/libt: struct t_stat"
  - "usr/lib/libthyla-rs: Metadata"
  - "pouch patches 0010 + 0019 + 0021: hand-rolled t_stat"
  - "go fork: Stat_t + sameFile"
  - "gopls robustio: FileID{Dev, qid.path}"
---
## Change protocol
Append-only. A field append bumps the kernel asserts AND every mirror above in
one commit (`mirrors-checked` in the chg note). Lesson embedded: a per-mirror
size assert verifies only that mirror — a stale mirror passes its own build
and overflows at runtime. All `.stat_native` impls zero `sizeof(*out)` so pads
cannot leak (I-13).
```

### 9.4 `record/decisions/dec-2026-06-20-weft-delivery.md`

```yaml
---
id: dec-2026-06-20-weft-delivery
type: dec
title: "Weft delivery: grant-is-the-share"
date: 2026-06-20
status: standing
decided-by: user-vote
affects: [sub-kernel-async-weft, inv-i37]
---
## Fork
How does the per-flow shared ring reach the guest Proc?
## Research
Plan 9 (mmap-the-server-file) · Fuchsia IOBuffer RFC-0218 · seL4 coordinator —
convergent: the mapper is the kernel, the capability is the flow fid.
## Options
A. Capability delegation (Burrow handle crosses netd→guest) — rejected: opens
   the deferred I-4 path; a dup-able cross-Proc handle to police.
B. Explicit decoupled SYS_FLOW_SHARE/MAP pair — rejected: two syscalls whose
   correlation must then be policed.
C. Grant-is-the-share: opening the flow's data fid IS the mapping. — chosen.
## The call
C, user-voted. The capability is holding the namespace-gated flow fid
(I-1/I-28); no free-floating handle exists to leak or mis-target.
```

### 9.5 Dossier skeleton: `system/kernel/ninep/sub-kernel-ninep-client.md`

Frontmatter as §5.1 (audit: hard; guarded-by I-9/I-10/I-11; validated-by
spec-9p-client [clean + 5 buggy cfgs], gate-smp; hazards
single-waiter-rendez, shared-stream-desync). Body carries the present-tense
mechanism (elected reader, tag demux, flow control with spill, a partial
frame kept by the client) and the Prosecution section absorbed from today's CLAUDE.md row — while
the #841→#845→#349→#375→#52/#53→#89/#90 saga lives entirely in `record/` and
`lin-9p-client`, reachable from the generated Provenance section. This split
is the schema's acid test: today that row interleaves both planes in one
stream.

## 10. Migration (summary; the full plan is its own doc)

1. **Commit 0 (scripture):** this schema + the linter + templates + empty
   spine + the re-declared authority chain (spec > vault > code > user
   manual).
2. **Pilot:** the 9P client end-to-end across all planes — dossier, lineage,
   full Record backfill (its audits are the richest), decisions, seams.
   Judge the shape here before the sweep.
3. **Sweep by subsystem** (not by arc — arcs overlap surfaces): for each, fuse
   its reference doc + CLAUDE.md row + ARCH §25.4 row + memory files into the
   dossier; distill history into skeletal chg/fnd notes; leave a stub at the
   old path; retarget pointers in the same commit.
4. **Registry passes:** invariants, specs, ABIs, locks, hazards, glossary,
   gates, seams, measurements — each mined from scripture + memory.
5. **View cutover:** generate; diff against the hand-maintained tables they
   replace; retire the tables (CLAUDE.md shrinks to constitution + pointers).
6. **Stub deletion** only after the linter's dangling-link pass is clean and
   a full-corpus verification (every heading of every retired doc accounted
   for) is recorded in a chg note.

Out of scope, unchanged: the TLA+ specs themselves, the user manual (since
2026-09-05 the Operator's Manual, a separate track in `docs/manual/` with its
index at `docs/OPERATORS-MANUAL.md`), git as the authority on code.
