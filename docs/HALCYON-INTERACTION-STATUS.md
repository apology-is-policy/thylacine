# Halcyon interaction implementation

Approved specification: `docs/HALCYON-INTERACTION.md`. Astra owns this arc in
`codex/astra`, coordinating with Main and Aux through Yip. Single-agent
implementation and self-review, as the operator requested; no independent audit
is claimed. The separate user-authority drafts remain untouched.

## Approved reusable systems (October 4)

The operator requested designs for the asynchronous lifecycle gap and replacement
of the 128 MiB shared-mapping stopgap. The concrete proposed contracts, prior art,
verified implementation fit, staged delivery and binding decisions are in
[ASYNC-MEMORY-DESIGN-REVIEW](ASYNC-MEMORY-DESIGN-REVIEW.md), with specifications
[ASYNC-SERVICE-LIFECYCLE](ASYNC-SERVICE-LIFECYCLE.md) and
[SHARED-MEMORY-ACCOUNTING](SHARED-MEMORY-ACCOUNTING.md). The operator approved both detailed contracts, including async-first order.
AS-0 ABI reservation and lifecycle verification are active; pickup is
[ASYNC-SERVICE-STATUS](ASYNC-SERVICE-STATUS.md). AS-2 now has exact descriptor lifetime, native admission, sharing/COW guards and bounded private request progress; private scope ownership/retirement and clients are still being implemented. These prerequisites passed50/50 clean default/SMP/kernel-UBSan boots. The operator
selected explicit provided-buffer pools to resolve streaming payload ownership;
see ASYNC-SERVICE-BUFFERS.md and AS-R7/AS-R8 in the async status. No async private
scopes, new memory accounts or clipboard client activation are claimed implemented.
The existing storage repair and its verified matrix remain separate evidence.

## Text selection in a transcript, HI-3 (December 25, proven in a guest)

Design: [HALCYON-INTERACTION-TRANSCRIPT](HALCYON-INTERACTION-TRANSCRIPT.md), on
`corona/transcript-text`, with main 44056536c merged. A tile's text can be read with a character caret,
selected with keys or the mouse, searched, copied to the clipboard and pasted at a prompt, and a
full-screen program's screen can be read with Ctrl+Shift+Escape. Both audit rounds are closed.
Section 10 holds three questions for the operator.

Guest runs, one image for each scenario, no kernel fault in any. The first three at 118e8ec08, before
main 44056536c was merged; the last two at 19d2ad5c7, with it (the scenario as of 70008885e):

| Scenario | Result |
| --- | --- |
| `ls-gfx-session` | 12 checks passed |
| `ls-halcyon-manual` | 33 passed |
| `ls-halcyon-lantern` | 11 passed |
| `ls-halcyon` (console) | 49 passed |
| `ls-halcyon-transcript` | all 9 legs passed |

The first four say that nothing around the feature broke. The fifth is the feature's own proof: a double
click, a drag past the tile's edge and one held at it, output that arrives under the reader, an accent and
a Korean syllable in parts, a tile that closes under a resting pointer, a button let go elsewhere, a
full-screen program, and history that expires while it is read. It took four runs, and each stop was the
scenario's own (S29-461, S29-477). What each leg would miss is known from the host tests' planted faults;
none was planted in a guest. The clipboard stays nondefault until its whole arc is verified.

## Hidden terminal storage (October 4, matrix verified)

HI1-R30: the original full-width mapping-pressure workload now passes with the
approved cooperative storage lifecycle, within unchanged limits. The failure
was 30387 mapped pages plus2613 requested exceeding32768 (128MiB), separate
from Halcyon's growable private heap. The original failed evidence is retained.

Scripture cfa478824 and model-first3a5c9a0e8 precede implementation. Owned content
surfaces opt in; hidden pixels retire only after client quiescence and backend
unbind. Semantic panes/jobs/transcripts persist. Fresh generation-bound weave
and present fids plus a complete unheld first repaint precede reveal. Allocation
or mapping refusal keeps the job and reports a visible retry notice. No kernel
mapping, PTY, service, fid or surface ceiling is increased.

Measured:122Tapestry+23libtapestry host tests, storage model287states/7named
mutants, all6existing present configurations/10namedmutants, and11actual-source
mutant failures. Fresh CI boot1830/1830. Original full-width16PTY/14controller
pressure and physicalF10 restore pass107.63s; all14controllers reconnect.
Native protocol36.67s verifies stale offers/fids, retained-map pin/nonalias,
full-first-frame gating, abort, later retry and legacy sibling. A real mapping
refusal after22retained generations recovers after release without losing the
surface; shell health/logout pass. Hidden output/resize/close60.29s has five
inspected1280x800 captures, including preserved output and the still-live shell.

Evidence: work/oct4-hidden-storage, including paired images, source pins,
failed fixture runs and self-review. The fixture corrections concern SQPOLL
progress and consume-once mapping grants; no failed run is labelled a pass.
The notice is implemented but a real Halcyon failed-reveal screenshot remains
unverified. Legacy media/manual regression passes71.60s with inspected captures;
hardware and failed-reveal notice qualification remain open;
the five-row SMP/UBSan matrix now passes all 50 boots, with zero corruption,
external-kill, inject-miss, timing or other classifications. The verified receipt
is work/oct4-hidden-storage/matrix-verified.json (implementation8b2212c0e);
all four protected drafts match their original bytes. No ASan, Pi,
minimum-display or Main landing claim. Clipboard
activation and application/modal work remain incomplete under HI1-R24.

HI1-R31 is repaired: the complete failing inventory was 13 masters, 39 stdio
slaves, 13 control and 13 readiness fids, plus two unopened roots: exactly 80.
The table now budgets six persistent fids per pair plus sixteen root/transient
entries (112 total), preserving the existing sixteen-pair limit. Deferred-read
and deferred-write bounds stay at 80 independently; a larger handle table must
not silently enlarge retained payload queues. No authority or syscall change.
(Superseded at the main merge, 2026-10-22: the merged code budgets main's seven
fids per pts -- the hosted kaua program's ready file is the seventh -- for 128
in all, and the selftest tile is seven; the 80-entry park ceilings stay, as
`MAX_PENDING`.)

The actual-table selftest exercises sixteen six-fid terminal shapes, headroom,
refusal, reuse and complete teardown twice. Three actual-dispatch legs each
park eighty data reads, readiness reads or writes, refuse operation 81 and
reclaim retained state. The first version of this new fixture bypassed response
buffer initialization and failed; correcting it to use dispatch resolved that
fixture error. The failed log is retained, not reclassified as a pass.

Fresh final CI image passes CPU1 boot 1830/1830 and all ptyfs startup
selftests. The native graphical run retains fourteen authenticated controllers
across sixteen live PTYs, enters physical Ctrl+Alt+F10 SAK, then verifies every
old connection is closed and all fourteen controllers reconnect/read/cancel
successfully. Final run: 107.68 s at 1280x800. Captures and exact source/image
manifests are in work/oct4-hi-pressure/graphics-1791094456386770000.

Evidence and single-agent review: work/oct4-hi-pressure. The earlier full-size mapping
failure is superseded by the matched hidden-storage witness above; the original
over-capacity scenario remains a failed attempt. This narrower
positive proves the existing sixteen-PTY envelope, not 32 controllers or all
pane shapes. HI1-R24 still owns mixed/multiple-session demand, the complete
allocation ledger and partial-output cancellation. Clipboard/modal clients and
status/caret integration remain unfinished; the feature is still nondefault.
Four separate drafts are preserved. No Main landing, fresh SMP/sanitizer/Pi or
minimum-display qualification. Option 1 in HALCYON-HIDDEN-WEAVE-REVIEW.md is now approved; the original
full-size workload and the subsequent 50-boot matrix now pass; hardware and
failed-reveal notice qualifications are still pending.

## Full-service admission repair (October 4)

HI1-R29 is fixed: the native owner keeps polling the listener when its slots
are full, accepts one endpoint per pass and closes excess endpoints before
allocating connection/protocol state. The former omission stranded a third
kernel 9P attach indefinitely behind two retained media clients. HSC processing
still precedes peer work, admitted peers retain their slots, and teardown still
returns quota only after descriptor close. No connection limit or ABI changes.

The actual native adapter fixture failed before the fix with both media peers
retained through the rejection deadline. After the fix it verifies prompt
refusal, readable admitted peers and slot reuse over three consecutive waves.
The repaired production source passes CPU1 boot 1830/1830. The final native capacity fixture passes in 35.76 s; existing native service-wire, deadline teardown and media-route regression pass on its matching image in 65.94 s. Only fixture tracing and bounded setup reclamation changed after the ordinary boot.

Evidence and single-agent review: work/oct4-hi-capacity. Four protected drafts
preserved; no Main landing or fresh SMP/sanitizer/Pi claim. The nondefault
interaction gate remains. HI1-R24 still owns the complete memory ledger,
maximum live-tile/multi-session demand and pending/partial-output SAK checks.
The 32-slot control reserve is an upper bound shared with MAX_PANES; containers
also consume that pane limit, so it is not a promise of 32 application tiles.

## Native clipboard adapter qualification (October 3)

An explicit nondefault interaction-qualification feature now lets the per-session
pane service route the interaction sibling through HIN1,
the existing Interaction owner and the ordered HIA/HSC channels. Accepted peers
are sampled from the kernel at every frame and admission receipt. Eight fids use
monotone local incarnations. Final writes park by exact tag/ticket; flush, clunk
and cross-fid Unbind remain usable while admission waits. Internal application
failures never fall through into media handlers. SAK closes nonmedia connections
and their pending, cached and partial output before cancellation acknowledgement.

Normal builds retain two media connections and do not expose interaction or its
locator. Qualification builds use 32 control, 2 media and 4 unbound handshake reserves.
Build with --set HALCYON_INTERACTION_QUALIFICATION=y (or the legacy
THYLACINE_INTERACTION_QUALIFICATION=1 shim); tools/build.sh supplies the
halcyond/interaction-qualification Cargo feature. The environment shim must be 0 or 1.
The broader pressure/failure qualification is still required before making it
a default or landing it in Main. Actual input
capacity plus all record allocations share 32 KiB; negotiated 9P frames are 8 KiB.
Read responses borrow existing snapshots into the accounted output buffer.
In that build, the image residual reserves 7.375 MiB payload/protocol storage, 512 KiB metadata
and mapping allowance, and the separate 128 KiB worker stack plus 4 KiB guard.
Compile-time bounds constrain each connection to 8 KiB, Link 48 KiB and Shared 16 KiB.
This is not a claim that kernel memory equals the userspace allowance: weighted
service rings, kernel 9P clients, outstanding RPC buffers and retained fids are
separate costs. HI1-R24 stays open for the complete kernel-pressure ledger and
all-slot/multi-session native workload before general activation/Main landing.

HI1-R28: the native poll now uses the earliest handshake/admission/transfer
expiry, so a quiet compositor cannot hide the deadline. The real 9P fixture holds
a WRITE without Rwrite for 30 seconds. Production close/join abandons callbacks;
a late reply on the retained 9P session cannot corrupt a fresh ring. This is
local I/O retirement, not remote rollback or proof of a malicious mid-frame peer.
Loom's existing mid-frame join trust assumption remains unchanged.

A first controller Bind may race the ordered foreground transition. The probe
retries only Gone/Busy pre-authority registration, with new IDs and 8 bounded
attempts separated by 20 ms. It never retries CommitCopy. Retained failed runs
show the stale epoch was refused. Other review fixes: cross-fid Unbind was
initially over-serialized; internal app errors could fall back to media parsing;
and the expanded service reserve was missing from the image residual.

Measured evidence: 554 Halcyon host tests, 160 actual-protocol tests and eight intended
mutant failures pass; typed build-config and production checks pass. Fresh default-off
CI CPU1 boot passes 1830/1830; native service-wire passes in 66.06 s, including the
30-second withheld-Rwrite teardown and late-reply isolation. Opt-in graphical clipboard
passes in 49.58 s, media/manual in 71.51 s and extended physical F10 SAK in 185.86 s.
The graphical runtime source hashes match final source; only typed build-config/schema
tests were added afterward.

The original diagnostic graphical run verified 20,000 bytes across two processes,
then F10 connection retirement and post-SAK reconnection in 49.48 s. Final captures
and exact source/image manifests are in work/oct3-hi-native. Single-agent
self-review; all four unrelated drafts preserved. No Main landing, independent
audit, Pi/minimum-display, fresh SMP/sanitizer, 32-controller/multi-user pressure
or native partial-output-under-SAK qualification is claimed. Interactive shell/
Nora clipboard clients, transcript modes and the accent INS/NOR/VIS chip remain.

## Application operation dispatcher (October 3, prepared and verified)

All ten HIN1 operations now dispatch through the existing Interaction owner.
Eight record fids share the connection's controller, exact admission target and
remaining input allowance. Local fid incarnations cannot be reused; the peer
and route stay pinned even after all fids are clunked. Native callers must
supply fresh peer metadata at request/decision time. The decision entry retires
a dead or replaced peer before Publish or CHECK can take effect.

Cached read replies retain only admitted-transfer coordinates. Each response
revalidates the transfer and borrows its immutable snapshot. A 64-byte inline
prefix plus borrowed payload is copied directly into caller-provided output
storage; no second text cache or temporary body allocation is required. The
explicit wire fixture checks every offset/count boundary and borrowed identity.

HI1-R26 (fixed before delivery): Unbind on one fid can cancel an admission on
another. Forward its completion immediately to that pending record; waiting for
the later drained HIA receipt would strand the application reply. HI1-R27 (fixed
before delivery): fresh peer checks are required at CHECK completion as well as
Publish. Peer exit retires pending work before a successful CHECK could publish.
Both are covered by intended source mutations. HI1-R24 remains open: the native
adapter still owes transport-budget subtraction and the complete allocation ledger.

553 Halcyon and169 libhalcyon host tests pass; the actual-source fixture passes111
cases and ten intended named mutants. Guest/probe and production checks pass.
A fresh paired CI image passes CPU1 boot1830/1830 and native service-wire36.54s.
Source pins, review, failed harness attempts and results are retained in
work/oct3-hi-dispatch. Original four draft hashes match; single-agent self-review.
No native two-process clipboard, new graphical/Pi/minimum-display or fresh
SMP/sanitizer qualification is claimed. This checkpoint does not change kernel
code, land Main, or expose the public interaction endpoint.

Next: wire this dispatcher into the actual accepted 9P connections; fresh native
peer sampling, the32/2/4 service pool and tag/Tflush routing; shared HIA completion
demultiplexing; retire application records and partial output before HSC ACK;
exercise overdue-write teardown and native two-client clipboard. Then connect
Nora and the approved modal terminal/status/caret workflows. The current native
Link still handles host Bind/Unbind only, so activation remains blocked.

## HIN1 transaction lifetimes (October 3, verified foundations)

Per-fid application records now validate fragmented typed requests, retain the
exact last request/result, and compare retries without a second body allocation.
A changed request with the same ID is rejected. Cancellation releases retained
bytes while preserving the ID watermark; completion tickets include a local fid
incarnation, preventing a late reply from attaching to a reused numeric fid.
These are prepared protocol components; the public clipboard endpoint stays off.

The service now retains ordered foreground observations on the exact live host
binding. `Interaction::publish_on` takes that observation plus injected kernel
peer metadata, retaining the existing fresh-peer completion check. Subject zero
before nomination ACK does not block preparation. This helper does not itself
sample an accepted native fd or connect the application dispatcher.

HI1-R24 (open integration obligation): simply adding replay caches beside the
media pump's full-size buffers would exceed the approved aggregate allowance.
The stream now reports its actual reserved input capacity to dispatch, honors
remaining input/output allowances, counts reply capacity and releases input
storage on cancellation. The forthcoming protocol adapter must supply all-fid
cache charges and the complete ledger; this change does not claim that total.
HI1-R25 (fixed): review reproduced collapsed wire failures in the new record
owner. Unsupported, too-large and invalid requests now preserve their existing
ABI errors, including empty writes. The red witness is retained.

538 Halcyon host tests pass. Actual-source fixtures pass records19 with10 intended
mutations, host observations19 with12, shared owner83 with16 and stream14 with9.
Guest Halcyon/probe and production Halcyon checks pass. Preliminary native image
native-1791054606410726000 passes boot1830/1830 and service-wire36.09s. Its pin
predates only the new record's error-map fix/harness; the final rebuilt graphical
pair graphics-1791054799884834000 includes that fix, passing media in71.74s
and physical F10SAK in89.66s. Captures are inspected at1280x800. No actual new
clipboard client, Main landing, Pi/minimum-display or fresh SMP/sanitizer
qualification is claimed. Evidence/review: work/oct3-hi-apprecords. Four protected
drafts remain separate; review is single-agent.

Next: full HIN1/9P operation dispatch and native peer sampling, completion
routing, cache/partial-output retirement before HSC ACK, overdue-write teardown,
complete allocation ledger and real two-client clipboard, then modal clients.

## Trusted host handoff (October 3, verified)

The sealed child's binding announcement now enters a bounded UI/service mailbox
with child PID and exact pane incarnation. The executor performs Bind/Unbind on
its ordered compositor channel, using the shared Interaction sequence. The UI
no longer blocks on the registration RPC. Raw remote success and locally usable
receipts have separate lifetimes: old remote observers must retire before a
replacement can bind; an earlier ordered Retired record wins over late success.
Refusal does not spin, and removal remains possible with all 32 slots occupied.

HI1-R23 (fixed, including fresh-host native regression): the old HSC
adapter restored local seat membership only on Join, leaving it absent after
an enabled NORMAL restoration. The normal snapshot now reinstates the generation;
previously this had no activated clipboard client. Remote terminal observers
survive SAK; controller authority does not. The runtime deadline path drops the
ordered ring before its registered storage and only then notifies closure.
A deliberately stalled-lane teardown experiment still remains before activation.

523 Halcyon host tests pass. The new actual-source fixture passes 17 cases and
eight intended mutation failures; guest Halcyon compiles. The preliminary native
pair native-1791051471493589000 passes CPU1 boot1830/1830 and real service-wire in
36.12s. Review then corrected a UI refusal edge: a pane legitimately lacking a
media route must keep its terminal. The final graphical pair graphics-1791051624023696000 rebuilds that source:
media passes in 71.65s and physical F10 SAK in 89.78s (empty, confer/use/abdicate,
wrong key, cancellation and restoration). A further 49.35s real guest run proves
a new third sealed terminal binds after SAK restoration and executes a command.
Prompt, restored workspace and new-terminal captures were inspected at1280x800. Evidence, source pins and failed harness attempts are retained in
work/oct3-hi-bindings. No public clipboard, Main landing or fresh Pi/minimum-display,
SMP/sanitizer qualification is claimed. Existing kernel code is unchanged.

Remaining: actual app HIN1/9P dispatch and fresh peer validation, authenticated
Publish/Check, pending/cache/partial-output retirement before HSC ACK, full
allocation accounting, real two-client clipboard tests and approved modal visuals.
Single-agent self-review and four protected draft preservation continue.

## Weighted connection admission (October 3, verified)

Operator-approved option A follows scripture commit 6d9cc4647. Connections now
cost one credit for the default class or four for bulk, with limits of 96 per
session, 192 across sessions and 256 globally. Global/combined ring ceilings
remain 32/24 MiB; the explicitly approved local share is 12 MiB. Connection
counts remain separate. The exact charge survives teardown and returns only
after storage is freed. A bounded diagnostic summary precedes detail rows.
HI1-R22 is closed for kernel admission. Clipboard dispatch and modal clients
still require the integration described in the route-lifetime section below;
this checkpoint does not activate them or complete their allocation ledger.

The actual-source allocator/interleaving fixture passes with eleven intended
mutant failures: bulk undercharge and wrong final return, local/combined limits,
retainers and allocation rollback. A fresh CI image passes ordinary CPU1 boot
1830/1830. Real service-wire passes in 35.97 seconds, including independent
clients, route lifetimes and cancellation-owner witnesses. Evidence:
work/oct3-hi-credits/native-1791046386688434000. The graphical pair,
graphics-1791046578879478000, passes session-media in 75.58 seconds and physical
F10 SAK in 87.97 seconds (empty, confer/use/abdicate, wrong key, cancellation
and restoration). Summary and prompt captures were inspected at 1280x800.

The full 50-boot matrix passed: ten clean boots each for default SMP1/4/8 and
UBSan SMP4/8. Every individual classifier result and all five category summaries
were checked: zero corruption, external kills, injection misses, timing or other
failures. Total boot exposure was 2,244 seconds; the complete runner took about
39 minutes including builds. Bake configuration was CLADE=0, GOROOT=1. The driver
retains raw logs only for failures; all fifty per-boot outcomes and the final
raw boot/harness logs are retained in work/oct3-hi-credits. This is SMP/UBSan
coverage, not an ASan, Pi or minimum-display qualification.

The startup capture reports 17 global connections using 26 credits: six session
connections use 12, eleven boot connections use 14, and one domain is retained.
This is not a full 32-controller or multi-user application workload. The complete
HI allocation ledger and real clipboard client qualification remain ahead.
The four original drafts match their preserved hashes; the matrix released its
lease. Review is single-agent, with no independent audit or Main landing claimed.

Earlier measurement caveats remain in the approved budget review: the October 2
serial redirection probe was correctly refused to a non-console graphical
process; its corrected capture's outer wrapper then signalled an exited process
group. Those logs remain separate from today's successful new native runs.

## Route lifetime adapter (October 2)

HI1-R21 (fixed): a live token could be retargeted, and coalesced removal/recreation
of the same token/leaf had no distinct lifetime. A red actual-source witness
reproduces live retargeting. The shared fixed route table now allocates nonzero,
non-reused incarnations, refuses occupied token/leaf changes, and keeps removal
possible at capacity/exhaustion. An unchanged live registration is idempotent.

Media fids pin their route when entering its token directory. Clone, parent
walk, open, read, write and stat reject a retired incarnation; stale transfer
operations release the matching accumulator and clunk still works. Completed
images retain the same identity, checked at mailbox publication and UI drain.
The service compares desired snapshots and retires old broker routes before
processing admission records, including coalesced identical-name replacement.

517 Halcyon host tests pass. The actual-source protocol/route harness passes 50
cases including shared codec/accumulator/stream cases, plus six intended named
mutation failures. The seat gate passes coordinator13, Lictor2 and route12, with
its nine intended failures. Guest Halcyon/probe checks pass. A fresh CI image
passes ordinary CPU1 boot1830/1830. Real SrvConn service-wire passes36.74s, including
an open fid held across replacement, rejected stale read/partial upload, queued
image retirement, fresh replacement pixels and two waves of two media clients.
Evidence: work/oct2-hi-routes/native-1790946887191531000. The fresh graphical
image passes session-media in71.34s and physical F10 SAK in88.40s (empty,
confer/use/abdicate, wrong key, cancellation, restoration). View, manual,
prompt and restored-workspace captures were inspected at1280x800; no new
minimum-display claim. Pair: graphics-1790947090886106000. The completed own
host build cache was removed with a manifest to preserve native build headroom.

The subsidiary context wording now matches root design/HIN1: applications name
contexts; authenticated host routes and fresh kernel peers establish ownership.
Existing UI Bind and ordered control both use the declared EventRing connection.
Host binding metadata, dedicated-owner Bind/Publish/Check dispatch, exact peer
resampling, runtime deadline close/join and app/cache/partial-response retirement
before HSC ACK still need integration, followed by resource accounting, real
clipboard clients and approved modal visuals. The ledger must reconcile the
older 32-control + 2-media + 4-handshake reservation with the newer ratified
16-connection session / 48-session-combined registry policy; no limit is silently
raised or activation claimed. Public clipboard remains disabled.
No Main landing or new Pi/minimum-display/SMP/sanitizer coverage; October 2 waiver
and protected draft preservation apply. Review remains single-agent.

## Deferred reply and cancellation transport (October 2)

The stream pump now explicitly parks one reply while continuing bounded input
processing, so a waiting admission cannot prevent Tflush. Park tickets are
nonzero and monotonically increasing. Resumption checks ticket and output-slot
availability before invoking the reply builder; stale, cancelled or busy results
cannot overwrite another response. Immediate media replies preserve their
previous serialization and completion-before-success order.

Cancellation discards buffered requests and wholly unsent output. If any byte
of the current frame was sent, the connection is permanently poisoned and must
close; no replacement suffix is emitted. Handler-owned cached/semantic state
still needs retirement by the forthcoming app protocol adapter before HSC ACK.
The owner also exposes durable drain-required state when an already-cancelled
CHECK expires without another application result, avoiding a future adapter's
mistaking None for no transport work.

513 Halcyon host tests, 11 stream cases with six intended mutations, 64 owner
cases with 16 intended mutations and guest Halcyon/probe checks pass. The first
wrong-ticket mutation matched two sites; the harness refused it and the match
was narrowed. Failed log retained. Fresh ordinary CPU1 boot passes 1830/1830. Real SrvConn service-wire passes
in 36.31 seconds, including the new deferred-reply witness and the existing
two waves of two production media clients. The paired artifact and source hashes
are retained in native-1790941886177916000. A Handler comment was clarified after
that run; its exact comment-only delta is recorded. No new graphical run is
claimed for this transport checkpoint. Evidence: work/oct2-hi-replies.

These primitives do not activate the clipboard endpoint or extend connection
capacity. Authenticated routes, complete app dispatch, real timeout close/join,
reply/cache retirement before HSC ACK, total accounting and native two-client
clipboard qualification remain, followed by modal clients and painting. No Main
landing or new Pi/minimum-display/SMP/sanitizer coverage. October 2 waiver and
single-agent review remain in force.

## Initial-seat registration and deadline core (October 2)

HI1-R20 (fixed): Interaction and Controllers still filtered Some(0) into None,
although HSC and ordered admission use zero for the initial normal seat. The
new composed register/copy/paste/retire schedule reproduced the refusal before
the fix. Both owners now distinguish zero from absence. An unchanged sample
preserves registration; a None/Some(0) round trip cannot revive old scopes.

Every shared-owner flight now uses the existing 30-second admission allowance.
Bind/Publish expiry retires provisional authority and emits one terminal result;
the slot remains occupied until exact completion or confirmed channel teardown.
Late completions independently check time. Clock regression fails closed; an
unrepresentable deadline is refused before state mutation. Transport closure
retires all controllers and transfers and permanently disables that owner.
The runtime adapter must still perform the actual I/O close/join before calling
that terminal notification; a timeout alone never licenses buffer reuse.

507 Halcyon host tests, 63 actual-source owner cases with 15 intended mutations,
and 37 controller cases with eight intended mutations pass. Halcyon and the
native source-sharing probe both compile for the guest. Evidence:
work/oct2-hi-initial-seat. The initial test syntax error and a custom assertion
message rejected by the mutant harness were corrected; failed logs remain.
Guest metadata compilation hit ENOSPC; removing this checkout's completed host
build cache allowed the unchanged guest check to pass. Older superseded passed
image pairs were removed with hash manifests for native build headroom; source,
logs, screenshots and failed-run evidence remain. Fresh native F10 SAK passes in 89.43 seconds on graphics-1790940969694285000,
covering empty episode, confer/use/abdicate, wrong key, cancellation and restored
workspace. Prompt and restoration captures were inspected at 1280x800. This
exercises real HSC seat transitions with app dispatch disabled; populated owner
timeout/copy schedules remain host evidence. No new CPU1 boot suite is claimed.

Public clipboard dispatch remains disabled. Next: authenticated route/context
and app dispatch, runtime deadline teardown and pending/partial reply retirement;
then aggregate resource qualification, native two-client tests and modal clients.
Single-agent self-review, protected drafts and October 2's explicit gate waiver
remain in force. No Main landing, fresh Pi/minimum-display, SMP or sanitizer result.

## Ordered service progress (October 2)

HI1-R19: after consuming an ownership record, the session service could sleep
before arming its next read. HSC's 250ms State timeout supplied eventual progress,
but unrelated seat wakeups should not be required to drain this journal. The
exchange now exposes bounded local work as a runnable hint; the service uses a
zero poll timeout only while such work exists. An in-flight read or a decision
waiting for its write completion stays asleep on kernel readiness. HSC remains
first in each executor pass, and no new polling timer or authority is added.

23 libtapestry host tests, 17 actual-source wire/channel cases plus the identity
predicate, ten intended mutations and guest compilation pass. The rebuilt image
passes normal media in 71.43s and physical F10 SAK in 89.22s, including wrong-key
refusal, cancellation and restoration. Prompt/restoration screenshots inspected
at 1280x800. No new CPU1 boot matrix, minimum-display or Pi run is claimed. Evidence:
work/oct2-hi-progress. Public dispatch remains disabled; the registration,
control-deadline, reply-cancellation and resource-ledger work still follows.

## Ordered ownership delivery (October 2)

The compositor now delivers terminal snapshots, focus loss, binding retirement,
seat reset and admission decisions through one ordered 80-byte stream. Its journal
fails closed on overflow, which merging the unread records excludes since December 29
(HALCYON-INTERACTION-ORDERED). The session executor drains it
independently of its HSC cancellation lane; coalesced drawing notices confer no
clipboard authority. One read and one write may be pending without sharing their
buffers; an early decision cannot escape before its write completion.

Evidence in `work/oct2-hi-ordered/`: Halcyon 501, libtapestry 22 and final
libhalcyon 168 host tests pass (691 across the three crates). Actual-source gates
pass 24 producer cases plus identity checks and six mutants, 57 composed owner
cases with nine mutants, and 16 wire/channel cases plus the declared-session
predicate with eight mutants. The full image passes ordinary CPU1 1830/1830 and
native ordered admission in 36.71s, including a parked read with progressing
writes, publication, focus A->B->A and retirement before the corresponding
receipt. Normal Halcyon session-media passes in 71.54s; physical F10 SAK
passes in 88.19s (empty episode, confer/use/abdicate, wrong key, cancellation,
restoration). Inline View, the trusted prompt and restored workspace captures
were inspected at 1280x800. Evidence is graphics-1790935933737513000. This is not
populated app-controller clipboard qualification or fresh 800x720/Pi coverage.
Focused images omit the GOROOT bake; Alpine/clade fixtures remain absent.

HI1-R17 (fixed): the first selector required the distinct console-renderer role,
which a declared Halcyon session does not carry. It now checks declaration plus
fresh kernel peer stripes, principal and liveness, consistent with HSR. The
actual predicate is exercised against identity changes and dead peers.
HI1-R18 (fixed): seat generation zero is the valid initial normal seat. The new
codec incorrectly refused it and poisoned its journal at the first publication.
The native trace recorded a valid Publish reply (focus=16, seat=0, foreground=3)
being rejected. Codec and actual-producer regressions cover zero; the named
reject-initial-seat mutation fails. Several diagnostic runs were needed because
compositor stdout is a readiness pipe, not its diagnostic console. An early
claim that the request had not reached Tapestry was disproven and corrected.
Temporary kernel diagnostics are removed; there is no kernel change here.

The mutant witness originally used unwrap/custom panic text, which the harness
correctly did not count as the required assertion witness; it now uses assert_eq.
An omitted Reply import in the added host fixture was also corrected. Failed logs
remain. Host disk ENOSPC during a bake was repaired by removing own disposable
host cache and redundant image copies, retaining logs, hashes and a failing
paired image. These failed builds/runs are not counted as passes.

Public clipboard remains disabled. Next: authenticated application registration
and HIA dispatch, control deadlines/drain and partial reply cancellation; then
total resource accounting and two-client qualification before activation.
Native clipboard clients and the approved modal status/caret painting follow.
Single-agent self-review: HALCYON-INTERACTION-ORDERED-REVIEW. No independent
review, Main landing, Pi/minimum-display or waived SMP/sanitizer result is claimed.

## Shared interaction owner (October 2)

`Interaction` now composes the controller table and Broker under one monotone
HIA request sequence and one in-flight slot. Local cancellation, disconnect,
expiry or SAK cannot free that slot until its exact completion drains. Pending
Bind carries its route incarnation before a controller exists. Host Unbind
retires local transfers first, even when its request later fails. CHECK now
rejects malformed zero focus receipts. Focus-only loss retains mode and uses
the earliest admission boundary; terminal nomination retirement cancels mode
and payload together.

The session HSC Link constructs the owner with its kernel-read principal and
applies joins/cancellation/stop to both subsystems. It does not yet issue
application HIA requests. Public clipboard dispatch remains disabled.

499 host tests, 49 combined actual-source schedules (12 new owner cases), nine
intended owner mutations, the unchanged 37-test/eight-controller-mutant gate and
no_std guest binary check pass. Evidence: `work/oct2-hi-owner/`. Self-review in
HALCYON-INTERACTION-OWNER-REVIEW; no independent audit claim. An ambiguous mutant
source match was narrowed, and a full-build probe import omission was repaired;
both failed logs remain.

Fresh native `graphics-1790931634423476000` passes the ordinary CPU1 boot
1830/1830 and physical F10 graphical SAK in 89.07 seconds: empty episode,
confer/use/abdicate, wrong key, cancellation and restoration. The 1280x800 prompt
and restored workspace screenshots were visually inspected. The controller table
is empty in this runtime scenario because application dispatch remains off;
populated cancellation schedules are host evidence, not native app qualification.
The focused image omits the GOROOT bake; no new Go, Alpine/clade fixture, Pi,
minimum-display, SMP or sanitizer qualification is claimed. Paired artifacts,
hashes and logs remain; the passed disposable guest disk was removed after
recording its hash. Source pins and four protected draft hashes match.

Next: ordered authenticated route/terminal/focus delivery, then HIA application
dispatch including control timeouts/drain and pending/partial reply retirement.
Ahead: aggregate resource ledger, two-client qualification, endpoint activation,
native clipboard clients and the approved modal terminal/Nora/status painting.
Keep the four authority/settings drafts separate. No Main landing; October 2's
50-boot/SMP/sanitizer gates stay waived. Older completed monitors stay paused.

## Controller lifecycle core and visual decision (October 2)

The operator approved accent-filled mode chips and Nora-style proportional
background blocks: thin INS bar, solid NOR character block, filled VIS spans
with a distinct head. Section 4 of HALCYON-INTERACTION records that choice;
the earlier open-frame preview is superseded. Native painting is still owed.

`controllers.rs` now provides the allocation-free 32-entry terminal lifecycle
core. Publication remains pending until its exact HIA receipt and a fresh live
kernel peer snapshot match. Controller generations never repeat; mode reports
have complete scopes, bounded inline labels and increasing sequences. Mode
lookup uses an exact externally chosen route, never a peer's claimed focus.
Disconnect, route/foreground/subject retirement and SAK return the exact old
Owner through the synchronous broker cancellation callback. A same-epoch change
of nominated subject also retires the controller (self-review R1).

Evidence in `work/oct2-hi-controllers/`: final Halcyon host 487/487; actual-source
controller/broker/store/codec schedules 37/37, including 11 new lifecycle tests;
eight named mutations fail their intended assertions; no_std aarch64 guest
library check passes. The initial mutant harness falsely rejected the correct
custom `field 2` assertion; its log is retained and the witness matcher repaired.
Review is single-agent, not independent. No new boot, graphical or Pi run is
claimed for this internal library addition. October 2's waived gates stay waived.

The core is not yet instantiated by the service executor and is not a peer
authenticator. Next: authenticated host route/context delivery, one HIA request
sequencer for setup/publication/checks, ordered terminal/focus events, application
protocol/reply cancellation, native clients and total resource accounting. The
public endpoint remains disabled. No Main landing or authority-draft changes.

## Dedicated cancellation and service owners (October 2)

The approved A barrier is implemented in userspace: Lictor requires an exact-
generation aggregate acknowledgement in addition to hardware retirement and
released keys before trusted input. Tapestry owns an independent bounded
coordinator on `/srv/tapestry-interaction`; each Halcyon session owns one service
executor, replacing its readiness-only worker. The executor owns the media
parser/connections, Broker, HIA channel and separate HSC cancellation lane.
There are no new kernel roles or syscalls. Public clipboard dispatch stays off.

HSR reservations are authenticated by the declared normal renderer connection;
HSC joins additionally match kernel stripes and a physical control connection.
A live peer's EOF does not cancel its obligation. Exact Cancelled, orderly
Retire or fresh kernel-confirmed process death can discharge it. Restoration
requires a fresh Join. Request/revision/registration counters never wrap.
Lictor opcode 66 preserves the shipped Cursor opcode 65.

The service moves completed rasters through two bounded slots and retains 32
route metadata records. Wake bytes are coalesced hints to durable state; a full
pipe cannot drop revocation. Publication precedes successful Rwrite. Route
rechecks retain the exact token so a replacement tile cannot receive an old
completion. HIA setup opens a movable File on the UI connection; the executor
constructs its own Ring without unsafe Send. An in-flight HIA buffer remains
owned until its real completion/teardown. The current channel is idle because
the public application/controller adapter remains incomplete.

Verification in `work/oct2-hi-seat/`: 13 coordinator and two Lictor gate tests;
17 libtapestry tests; the prior migration host run totals 524 (Halcyon 476,
libtapestry 17, Lictor 31). Eight intended barrier mutations fail at their named
assertions. Two actual-source route schedules pass; the leaf-only mutant fails
at the replacement-tile assertion. Native service-owner tests cover independent
progress, failure, joined stop, FD rollback and 16,384 coalesced wake hints.

Native `native-1790920987886335000` passes ordinary CPU1 1830/1830, admission
(36.94s), media wire (36.55s), and physical F10 parked GPU/present (44.65s).
The deterministic fixture parks a real ordinary QueryDisplayInfo RPC after the
coordinator observes QUIESCING; the log proves Lictor has parked it before
aggregate ACK. The application present remains pending through trusted input;
both complete after restoration. This forces the post-chord parking schedule;
it does not separately measure a pre-chord queued-request race. The stalled participant never reaches
EXCLUSIVE and restores in 6,660ms including the 1,500ms failure notice.

Final native `native-1790921264443297000` passes CPU1 1830/1830 and, using the
explicit opt-in qualification probe, media wire (36.73s) plus before/after-post
failure, process exit and repost (36.51s). Both media clients finish while the
UI deliberately does no service work. This is registry recovery, not graphical
session restart. Final focused images opt out of the GOROOT bake to fit host
disk space; earlier foundation default images passed, but no new Go toolchain
qualification is claimed. Paired kernel/ramfs/pristine pools, hashes, logs and
screenshots remain. Passed disposable guest disks were removed with hash records.

Final graphical `graphics-1790921444675376000` passes session media (72.54s)
and physical F10 authorization (90.65s): View, PNG/JPEG Gallery, manual history/
theme, Gallery restoration, confer/use/abdicate, wrong-key and cancellation.
The 1280x800 manual-history and trusted-prompt screenshots were visually inspected.

Review findings and repairs are in
`docs/HALCYON-INTERACTION-SEAT-IMPLEMENTATION-REVIEW.md`. The earlier probe's
post-ACK console write parked during EXCLUSIVE; its witness now prints after
restoration and the harness observes the kernel's episode marker. A stronger
fixture initially looked up the request's zero reservation instead of the reply
ID; its failed run remains, followed by the corrected passing run above.

Remaining HI-1: application/controller nomination and incarnation handling,
ordered focus/terminal delivery, full activation resource ledger, persistent
clipboard protocol/application replies and their cancellation before ACK, native
clients and two-client endpoint qualification. This checkpoint enables the seat
barrier and migrates existing media; it does not expose a clipboard endpoint.
HI-2's mode widget and Nora/ut workflows follow. Four authority/settings drafts
remain separate, no Main landing, single-agent self-review only. October 2's
50-boot/SMP/ASan/UBSan waiver applies; no fresh Pi/minimum-display qualification.

## Asynchronous clipboard admission (October 1)

The clipboard broker and asynchronous Tapestry channel now work together in the
native admission probe. HIA1 uses one setup-opened ctl on the existing connection,
with serialized increasing request IDs and exact cached success/error retries.
Loom SQPOLL carries WRITE/positioned READ without a per-action open, thread or
blocking UI wait. This closes the synchronous-per-admission mismatch: Loom's
walk/open opcodes remain unimplemented and are not needed for the hot path.

The broker owns one pending decision and its exact authenticated scope/target.
Get pins before CHECK; Commit validates and reserves before CHECK. Wrong, stale,
duplicate or retired receipts cannot authorize a new operation. Ordered focus
loss retains the earliest epoch boundary for pending Get/Commit; an earlier
admission may finish, but a later returned focus cannot revive an old request.
Begin/unprepared writes cancel on focus loss. Controller death, disconnect and
trusted-seat generation changes invalidate pending operations and transfers.

Evidence: `work/oct1-hi-broker/`. The 476-test Halcyon host suite and 30 actual
broker/store/codec/exchange controlled tests pass. Seven intended broker/channel
mutants and six existing compositor mutants fail at their named assertions.
The compositor fixture also verifies exact retry caching, failed-decision caching,
changed-body/old-ID refusal and increasing-request reuse. Guest checks pass.
Native image `native-1790869446286918000` passes ordinary CPU1 1830/1830 and the
extended admission probe (40.16 seconds, exit zero): real asynchronous copy,
background get denial, exact snapshot bytes after focus loss, broker disconnect cleanup/retention and in-flight channel drop. The final formatting and
compile-time metadata bounds followed that native run; graphical verification
uses those bounds. The native probe is a controlled registered subject, not an
application peer-registration test. No clipboard endpoint is activated.

Remaining HI-1: app/controller nomination and incarnation handling; ordered
focus/terminal/seat invalidation delivered into the session's broker before
completion; full resource ledger and persistent protocol adapter; direct native
clients and two-client endpoint qualification. HI-2's mode widget and Nora/ut
clipboard workflows follow. Four separate drafts remain protected, single-agent
review applies, and October 1-2 50-boot/SMP/ASan/UBSan gates remain waived.

Final graphical image `graphics-1790869744784923000` passes session media
(75.74s) and physical F10 SAK (93.40s), both exit zero. Real sealed terminal
registrations succeed; View, PNG/JPEG Gallery, manual history/theme, Gallery
SAK restore, confer/real authority/abdicate/wrong-key/cancel remain working.
The 1280x800 manual-history workspace and trusted-prompt screenshots were
visually inspected; no new visible UI or fresh Pi/minimum-display qualification
is claimed. Final source pins and four protected draft hashes match. Vault
render/lint passes (1414 notes, zero failures, one pre-existing staleness warning).
Single-agent review is recorded in `work/oct1-hi-broker/self-review.md`.

## Terminal admission checkpoint (October 1)

The next HI-1 slice implements sealed Kaua binding announcements and Tapestry's
ordered terminal controller/focus admission. Kaua subtag 9 preserves shipped
SyncBegin/SyncEnd 7/8; Halcyon supplies the actual spawned child PID and owned
leaf to the compositor. HIA1 Bind/Publish/Check/Unbind rides the declared session
ctl; kernel observer STATE/WATCH/ACK/CHECK and exact surface lifetime gate it.
Application clipboard authority remains inactive. Async broker receipt matching,
ordered cancellation, direct graphical clients and the mode widget remain next.

Evidence: `work/oct1-hi-admission/`. 57 Kaua, 149 libhalcyon and 112 pure
Tapestry tests pass; the actual compositor admission fixture passes 14 tests,
and six intended source mutants fail at their named assertions. Source review
fixed newly accepted connections accidentally consuming watcher poll results,
request-time SAK generation changes, identity overflow and ctl reply offsets.
The first native run was interrupted by host ENOSPC; QMP confirmed io-error.
The second passed ordinary CPU1 1830/1830, then the probe killed itself with its
synthetic terminal's close-induced hangup. Notes handling now waits for the asynchronous master-clunk notification. The
corrected native image `native-1790867780923570000` passes admission (40.23s)
and observer (39.97s). Final guarded source passes the extracted production
identity-exhaustion test and six named mutants in `final-fixtures/`.

Graphical image `graphics-1790867967117463000` passes session media (76.29s)
and dedicated physical F10 SAK (94.48s), both with actual exit zero. Both real
terminal tiles register their sealed host binding; no registration refusal is
logged. View, PNG/JPEG Gallery, manual history/theme, grant, abdication, wrong
key and cancellation are covered. The 1280x800 workspace and prompt captures
were visually inspected. This is no new Pi, 800x720 or graphical failure-recovery
qualification. The ordinary CPU1 1830/1830 run preceded probe-only cleanup and
the final surface-ID checked-add guard; the final graphical tests use that guard.
All source pins and four protected drafts are exact. Self-review, retained
failures and scope limits are in `work/oct1-hi-admission/self-review.md`.
The October 1-2 50-boot/SMP/ASan/UBSan waiver remains explicit. No Main landing
or live clipboard/mode widget is delivered by this checkpoint.

The operator explicitly authorized obvious-bloat cleanup. Four older worktrees'
ignored Cargo caches were removed with unchanged source/index/HEAD/status; stale
Thylacine/Stratum TLC states were archived before removal. Receipt:
`work/oct1-space-cleanup/receipt.json`; physical recovery 4.73 GiB (APFS shares
many blocks behind the approximately 60 GiB directory totals). No source,
branch, counterexample, screenshot or paired boot artifact was removed.


## D7 activation (approved October 1)

The operator approved the concrete contract in
`docs/SRV-SESSION-REGISTRY-DESIGN.md`, including the new factory role/ABI and
resource partition. Scripture landed before consumers. O1-SRV-1 is implemented
and functionally verified: private roots, routes, poster death, quotas and real
session regressions. Final delivery steps are tracked below. Work/evidence: `work/oct1-srv-sessions/`. Baseline
CI console login returned 14 connection rows in one global diagnostic snapshot;
it is neither a peak measurement nor a per-session charge measurement. All four
protected drafts remain byte-exact; the baseline VM exited and Mac was released.

D7 completes the contract ratified in scripture `7c723cb58`. The first real
three-user overlap exposed Corvus's singleton AUTH restriction (D7-R1). Its
existing multi-owner model is now implemented as eight connection-owned records.
A second session for the same principal then exposed Stratum's singleton home
DEK lease (D7-R3). An isolated Stratum worktree now proves each new token and
retains the key until the last lease ends. Both are required dependencies of the
approved multi-user acceptance, with no new wire/disk formats or capability bits.

Latest ordinary evidence `runtime-1790859547205293000` passes CI build,
CPU1 boot **1830/1830**, three distinct overlapping login shells, a second
same-user login, logout with surviving home access, **twenty distinct login/
logout cycles**, and console inventory. The readiness witnesses use lowercase
commands through `tr`, so terminal echo cannot satisfy them. The create-cycle
failure exposed D7-R4: dirty home data left after DEK eviction made an unrelated
whole-pool fsync fail ELOCKED. The isolated Stratum fix drains dirty buffers
under EX before key removal. Its public filesystem regression now passes;
15 Corvus mount tests pass, including bad-proof/live-key mismatch refusal.

Haul evidence `haul-1790860032829361000` passes the real OpenSSL npxf service
with cora and susan held live beside interactive michael: denied unprivileged
post, trusted grant, encrypted mount/read, remote marker, refused second mount,
unmount, hangup, repost and abdication. Inventory witnesses **three domains**.
The first attempt never booted because its QMP socket path was too long; short
unique `/tmp` sockets fix that harness failure (D7-T3).

Corvus's actual session module passes three host tests/four intended mutants;
Stratum's actual lease functions pass/four mutants; transport admission passes/
eight mutants. The compiled kernel/libt/Rust ABI fixtures agree. The new factory
allocation-boundary fixture passes and rejects three reference-leak mutants.
The first factory harness extractor/negative diagnostic was corrected before
acceptance; earlier failure logs are retained.

Graphical media and Lantern pass in `graphics-1790860141254336000`. The outer
runner's 600-second budget interrupted a still-progressing manual scenario
(D7-T4); that is **incomplete**, not a pass or a guest assertion failure.
The same pinned image passes the full manual scenario in 641.97 seconds and
dedicated F10 SAK states in 191.75 seconds, with fresh pools, in
`graphics-followup-1790860998507733000`. SAK includes real authority, denial,
abdication, cancellation, expiry and five-failure lockout. Screenshots are
1280x800; no fresh 800x720 or Pi qualification is claimed.
Final ordinary CPU1 boot passes 1830/1830 with the additional cap-posted route
and spawn-entry refusal tests in `native-1790862154801753000`. All overlap and
twenty-name probes pass again. An empty-process-group cleanup error interrupted
the native runner after observer PASS/EOF (D7-T6); followup uses the same pinned
image and checks actual exits. `native-followup-1790862433207487000` passes
observer (41.56s), readiness (44.11s), and service-wire (41.27s), each with exit
zero and an empty owned process group after bounded child reaping. Stratum host checks cover all 73 CTest targets: 72 passed on the first full
run; the superseded singleton expectation in test_corvus_provision was updated
and passed independently with production unchanged. Its dependency is committed
as `61dde3727921e70e2c72fbd3c9e2044a192f4a54` on the isolated
`codex/astra-session-dek` branch. All eight Corvus model negatives pass their
expected-failure check. Vault render/lint passes: 1412 notes, zero failures,
one existing staleness warning (63 dossiers). Source pins and all four draft
bytes are verified; normal hooks guard this checkpoint. The local commit
receipt is `work/oct1-srv-sessions/committed.json`. No Main landing is claimed.

The first runtime wrappers passed an ignored `--cpus` argument to test.sh; those
early ordinary boots were SMP4 (console runs CPU1). Corrected wrappers now use
`THYLACINE_TEST_CPUS=1`; earlier evidence must not be called CPU1 ordinary boots.


Measured console demand in `haul-measured-1790862575463068000` (exit zero,
42.18s): three live users consume 4+4+4 session connections before mount,
12/48 aggregate and 22/64 global, with 3/16 retained domains. After a completed
read while Haul remains mounted, the active session uses 5/16, the other two
4 each, aggregate 13/48 and global 23/64 (boot 10). Remaining margins at that
snapshot are 11 active-session, 35 session-aggregate, 41 global connections,
and 13 domains. These are measured snapshots, not peak-workload guarantees.

## Registry repair pickup (October 1, after reconciliation)

O1-SRV-2 (fixed and verified, October 1): the documented 64-connection
memory bound was only a pre-allocation `created - freed` check. Concurrent
opens could both pass it; constructors in flight were not counted. Admission
now reserves atomically in `srvconn_create` before allocating and returns the
reservation after failed allocation or final destruction, never at transport
teardown. The numeric bound is unchanged; no session authority or ABI is added.
Default build and CPU=1 boot pass 1830/1830. The native fixture covers all
three allocation failures, in-flight admission and retained teardown/final-free
ordering; five deliberate mutants fail as intended. Source pins, self-review
and evidence are in `work/oct1-srv-admission/`.

The unchanged full Corvus model run is INCOMPLETE: its 180-second limit expired
with 5,643,365 distinct states and 2,658,591 pending at the last progress report.
No counterexample was observed; this is not a clean-model pass. Its eight
existing buggy configurations all produce their intended counterexamples. The model does not
represent constructor/CAS allocation admission; the focused C fixture does.

The operator waived Astra's 50-boot, ASan, UBSan and SMP gates for October 1-2
(Europe/Prague). Focused tests, ordinary single-CPU boot, applicable existing
models, self-review and normal hooks remain. No new matrix result is claimed.

Qualified reconciliation is committed as `db2aa73fe`; all four completed
monitors are paused. Astra is now addressing the old registry capacity/lifetime
queue. The first prerequisite adds covering registry refs to listener table
slots and `handle_get` snapshots, including poll's hold-until-sweep path.
Mortal-registry regression fixtures cover namespace removal, concurrent-close
ordering through a retained snapshot, and handle-allocation rollback. This is
an internal lifetime repair under STALK-DESIGN 5.1, not a new posting policy.

O1-SRV-1 owns the open exhaustion repair: the boot registry still has 16 slots;
trusted tombstones retain their names to prevent unauthorized restart claims.
Do not free those names or merely enlarge the constant. Per-session registries
remain the selected D7 direction, but userspace creation, inherited system
service routing, per-registry poster death and connection fairness still need
their implementation contract completed. This prerequisite alone does not
close that item or activate session registries. Evidence for the current work
is kept in `work/oct1-srv-lifetime/`. Default build and boot pass 1830/1830;
three isolated source mutants fail at their intended new assertions and four
existing model mutant configurations produce their expected counterexamples.
The full 50-boot default/UBSan matrix finished at 09:34 UTC: **50/50 PASS**,
ten boots each at default SMP 1/4/8 and UBSan SMP 4/8. All five rows report
zero corruption, external-kill, injection-miss, timing and other failures.
`matrix-verified.json` verifies every individual boot and row summary against
the pinned source/index. All four original authority/settings draft bytes
were restored; Mac and Pi are free. No new graphical or Pi qualification is
claimed for this kernel-only prerequisite. The separate registry capacity,
poster-death routing and per-session fairness work remains O1-SRV-1.
The listener/poll-retention seam is closed by this checkpoint; review remains
single-agent, not an independent adversarial audit. Main/Aux received Yip
notes 57/31 when this scope started. Normal hooks and Vault checks precede
commit; the checkpoint receipt is `work/oct1-srv-lifetime/committed.json`.


## Current pickup (October 1)

The operator approved resuming qualified Main/Aux reconciliation, reviewing the
unfinished stop/wakeup branches, then controller/focus admission and clipboard
work. Main and Aux are reported asleep; use Astra's checkout and Yip identity.
The prior three checkpoint monitors remain paused. No peer checkout, branch,
process or unexpired lease has been changed.

Main `8746a8a24` is reconciled in Astra checkpoint `5886686cb`; qualified
Aux `6df985512` is reconciled by this merge into that checkpoint. The composition keeps
Astra's PollWorker/Stream transport and adds Aux's media diagnostics and image
read cap. Both documentation histories and Cargo member sets are retained.
TC-1b is cleared and included; the September statements below are historical.
No unfinished stop/wakeup branch has been imported.

Fresh combined-tree evidence in `work/oct1-reconciliation/`:

- Full default image build and boot **1830/1830 PASS**.
- Full Mac host gate: **30 crates, 2275 tests PASS**, one Haul test ignored;
  69 libutopia tests remain stranded by the host feature configuration.
- Compiled PTY ABI fixtures: C/kernel, C/libt and Rust agree on 200 bytes;
  HIN1 C fixtures pass all 20 frozen request/response vectors.
- Graphical media, Lantern and full manual workflow: **3/3 PASS**. Lantern
  includes picture/aside, synchronized output, 200% scaling and Super+K.
- Physical F10 SAK: **3/3 PASS** (conferral 93 s, states at 1280x800 188 s,
  recovery 69 s), with serial authorization disabled. Real authority,
  abdication, denial, cancellation, expiry, lockout and recovery are witnessed.
  Current screenshots are in `graphics/` and `graphics/sak/` below the evidence
  directory. No new bare-metal or Linux runtime coverage is claimed.

The CI console image also builds; native observer, readiness and service-wire
all pass (40 s, 42 s, 39 s). The stable debug-stop and PTY-stop models verify
four clean configurations and 17 intended named counterexamples. The first
local checker attempts rejected valid TLC output (action-property wording and
multi-property PTY cfg selection); those logs are retained. The final validator
checks exact source/config bytes, actual exit receipts and named violations.
This does not qualify the separate unfinished stop/wakeup branches.

The full matrix completed on October 1 at 08:35 UTC: **50/50 PASS**, ten boots
each for default SMP 1/4/8 and UBSan SMP 4/8. Every row reports zero corruption,
external kills, missed injections, timing exceptions and other failures. The
runner exited zero, restored all four draft bytes, and released Mac. The
log validator matched all 50 individual PASS records and five row
summaries to the pinned source/index; see `matrix-verified.json`. This is
single-agent verification and self-review, not an independent adversarial audit.
The full image excludes the optional Clade/GL/storm fixtures; their skips remain
visible and do not count as coverage. The pristine default kernel/ramfs/pool/key
pair is saved in `aux-default-pair/`; the native console pair is separate.
Four protected authority/settings drafts match `preserved.json`; builds use
index versions of the kernel test files and restore the draft bytes in finally.
Never stage those four files from the working tree. The merge is not a Main
landing or clipboard activation.

The old Main queue was rechecked against this tree and fresh boot: registry
headroom, Tapestry startup system-tier reads, the Lictor production debts and
both ut spawn/foreground findings remain open. Blur is closed by the operator's
solid-background choice. See `docs/ASTRA-2026-09-24-STATUS.md` and the owning
Vault dossiers. Registry capacity/lifetime is first in that repair queue after
this reconciliation; the historical 15/16 count is not presented as a new count.

O1-R1: the first full Mac host run passed 29 crates/2159 tests but failed one of
manual's 72 tests: the elapsed-time scaling assertion (11.845ms at64KiB,
116.061ms at256KiB). The unchanged manual suite passed72/72 in isolation.
Paired wall/thread-CPU diagnostics reproduced the failure under controlled
contention: large-input best wall103.347ms versus CPU samples70.540/42.597/
56.352ms. Quiet samples scale4x. The assertion was charging time off-CPU to the
renderer. The correction measures per-thread CPU on Unix, retains wall-time
diagnostics and the existing limit; the clock witness passes and rejects a wall-clock mutant, and a quadratic
work mutant fails the scaling assertion. Three corrected contention runs pass;
the full corrected manual suite passes 73/73. Together with the unchanged
29 crates from the initial gate, this gives 2232 passing host tests. The default
Main-only boot gate passed 1816/1816. The combined-tree evidence above
supersedes that checkpoint's pending qualification. The initial failed gate
remains evidence and is not relabelled as a pass.

Open integration queue: O1-2 Main waiters-stops6459c24e2 still has its recorded
Loom-role model gap and resume-witness/comment audit corrections; O1-3 Aux
aux-3-stay-stopped e7d1c0b46 includes fixes labelled UNBUILT. Review both against
each other before importing. HI1-R14 Linux host classifier and HI1-R16 host
allocator fixture cleanup remain separate debts. I-47's same-principal media
policy does not replace foreground ownership for clipboard requests.

## Current pickup (September 25)

Main 473cd0c0 is reconciled with Astra's 1f87fc69 connection-capacity checkpoint,
including cleared TC-1a. The merge carries this note; its commit receipt and
verification evidence are in work/hi1-main-evidence/. All required default,
SMP/UBSan, native and graphical checks have completed. See the final reconciliation
result below for measured coverage and the separate Linux harness limitations.
Do not execute any older commit-only runner. The reconciliation heartbeat pauses
after the normal-hook commit and Main/Aux notification; all three older monitors
remain paused. No resource lease is retained.

No live clipboard endpoint is enabled. Session media on PollWorker is committed
as 32734353; pool admission remains pure and inactive. Controller/host and ordered
Tapestry admission, aggregate protocol buffers and complete kernel-resource
accounting still precede 38-connection activation. TC-1a 1cc9a300 is included in
the Main reconciliation; Aux TC-1b remains uncleared. The operator reports Main/Aux
asleep until Monday and authorizes resource use (September 25); keep Yip informed,
preserve their leases/checkouts/processes and the four separate authority drafts.

## Delivered source checkpoint

HI-0 provides the five standard 24-logical-pixel pointer shapes, scale-aware
geometry/rasterization, surface-owned shape preferences, Tapestry hover/divider
selection, and Lictor's private VirtIO cursor plane. Operation 65 accepts only a
standard shape, supported scale, position and visibility. The cursor queue has
one outstanding chain with checked retirement and retained DMA on ambiguity.
Trusted takeover replaces the cursor with transparent pixels and hides every
output before acknowledging exclusion; restoration republishes normal state.
Cocoa's forced host pointer is disabled by default.

HI-1a provides the HIN1 envelope, exact request/response bodies, error mapping,
canonical clipboard-text validation, a bounded fragmented receiver and twenty
matching C/Rust fixtures. There is no clipboard
endpoint, controller registration, Nora bridge or mode widget
change yet. See `HALCYON-INTERACTION-ABI.md`.

## Verified on September 24

- Main's verified `5857b6bf` was integrated as `08c26509` with normal hooks.
  This includes B-1c, the Aux seal/HN-1 merge, both lantern and heap-probe, and
  the current native allocator. No authority drafts entered those merges.
- The CI boot image built successfully (`work/hi0-build.log`). The build script
  temporarily used the index versions of two authority test files, then restored
  their exact draft bytes. All four preserved draft files match the saved stash.
- 274 current-source Linux/aarch64 host tests pass: libhalcyon 141, libtapestry
  10, Lictor 28, Tapestry 95 (`work/hi0-pi-host-current-main.log`). Earlier
  Thylacine cross-checks and release links also pass, as does the native C wire
  fixture. Earlier logs remain under `work/hi0-pi-*` and `work/hi1-pi-tools.log`.
- `ls-halcyon-pointer` passes in QEMU/KVM at 1280x800, scale 100, with both
  virtio-gpu-pci and virtio-gpu-gl-pci. The latter has a real VirGL 3D compositor
  surface on the Pi GPU. Five shapes, both edges, divider selection, owner exit,
  SAK transparent exclusion and restoration are witnessed. Both boots report
  1691/1691 kernel tests. Evidence: `work/hi0-{2d,gl}-pass.log` and
  `work/hi0-pi-runtime-{2d-fixed,gl}.log`.
- Eight raw scene captures per backend retain the exact flat fixture pixels,
  without cursor pixels/trails (`work/hi0-pi-pixels.log`). That assertion is now
  also in the capture harness. Real captures are under `work/hi0-{2d,gl}`.
  Each includes the raw framebuffer, actual VNC AlphaCursor plane and a JSON
  witness. The composite uses the guest-acknowledged position because QEMU VNC
  does not transmit pointer position. No host pointer or replacement mockup.
- All three accelerated graphical SAK scenarios pass: `ls-graphical-sak`,
  `ls-graphical-sak-states`, and `ls-graphical-sak-recover`. These cover real
  authority witnesses, interrupt/abdication, denial/cancellation, true expiry,
  five-failure lockout, held-chord failure and recovery followed by conferral.
  Logs: `work/hi0-pi-sak-gl.log` and `work/ls-ci-ls-graphical-sak*.log`.
  Actual captures: `work/hi0-sak-gl`.

The separate KVM boot/probe gate passes (`work/hi0-pi-boot-gate.log`). Its
production compile row skipped because this isolated runtime staging lacks
`build/generated`; external Alpine/clade rows also explicitly skipped. Those
are not coverage. The final harness run includes the newly embedded raw-pixel
assertions and passes (`work/hi0-pi-runtime-gl-final.log`,
`work/hi0-gl-final-pass.log`, captures `work/hi0-gl-final`). These results
qualify the named composed paths, not all HI-0
requirements or all production configurations.

## Architectural findings and remaining qualification

Tapestry's CPU mirror is incomplete for GPU-only content. A software cursor
cannot safely erase/restore from that mirror. VirtIO uses its hardware cursor
plane; future software backends must supply a complete cursor-free scene and
proper damage integration. QEMU VNC ignores visibility alone, requiring the
transparent replacement before hide. Queue scratch, image and controlq storage
are disjoint. Images reach cursorq only after checked controlq upload.

Cursor waits retain the longer controlq readback allowance even if readback
retires first: both queues share the device loop. This prevents a false timeout;
input latency under load is recorded by `ls-halcyon-paste-latency` (e6e723cf9,
work/nov03-mm1/pl4: typing first output p50 2.4-3.5 ms; under the 24,399-byte Nora
paste p50 3.2 ms; under the 4,000-byte ut paste p50 10.2 ms, settle 84.5 ms, frames
up to 37.0 ms; numbers in ASYNC-SERVICE-STATUS AS-4). An idle halcyond dispatches about 20 times a second
(the caret blink, its presents and the seat): the service worker woken on every UI pass was fixed by
76bd5710b, tapestryd's frame ticks by vote 144's opt-in (d3e786300; q-fo1 +195..+202 per 10 s, was
+638..+780; OPEN-BUGS 2026-11-17T11:10Z). Coordinates follow current display
geometry rather than stale boot EDID. App preferences die with surface ownership.

Still open: explicit application relative-pointer capture and its client
migration (relative motion is not capture); direct-scanout qualification;
additional scales/modes and failure-injection matrix; production-feature and full sanitizer qualification; Pi bare-metal backends.
The existing `ls-gfx-panes` direct-scanout harness assumes the legacy console
image and hard-codes HVF, so the Halcyon image cannot honestly substitute for
that row. `docs/manual-drafts/19-pointer.md` remains a draft, not installed help.

## Corrected failures

HI0-H1: the first pointer run expected an arrow at (640,400) after the demo
closed. The restored split correctly puts its divider there. The fixed harness
asserts resize-h, then moves into the right tile and asserts arrow. Both 2D and
VirGL reruns pass. Original failure: `work/hi0-2d-h1-failure.log`.

The first invocation used the abbreviated scenario name `halcyon-pointer`,
which was refused before boot. Use `ls-halcyon-pointer`. Earlier isolated Pi
checks initially lacked theme fixtures and used string comparisons for byte
argv; both were corrected and the failed evidence retained. During the Main
merge, an old compiled Quaestor produced a stale coverage view. Rebuilding the
helper from the current source and rendering again passed normal hooks.

## Preservation and pickup

Permanent worktree: `/Users/northkillpd/projects/thylacine-astra`. Isolated Pi
work directory: `/home/cora/projects/thylacine-astra-hi0`; Rust is under
`/home/cora/.cargo/bin`. The agents' shared Pi checkout was not changed. Paired
boot artifacts were SHA-256 verified (`work/hi0-artifacts.sha256`).

Never stage all files. Preserve `.claude/settings.json`,
`docs/USER-AUTHORITY-DESIGN.md`, `kernel/test/test.c`, `kernel/test/test_devproc.c`
and unrelated `work/` evidence. Safety stashes remain referenced by
`work/hi0-main585-stash.txt` and `work/hi0-merge-stash.txt`; the earlier patch is
`work/hi0-before-merge.diff`. `work/hi0-compile.py` preserves the authority test
files for builds. The compiled `work/quaestor` now matches current source.

HI-1 next connects the pure clipboard store to
authenticated controller ownership and focus integration. HI-2 adds mode reports
and Nora's Space-y/p bridge. HI-3 adds transcript motions/search/typed paste.
HI-4 joins Main's Boosty fields; HI-5 closes workflows and manuals. No extra
9P registry slot or Mycelium dependency is introduced.

The queued verification is complete. Pi was released after 20 minutes, with no
QEMU left running. The heartbeat `resume-halcyon-after-yip-lease` is PAUSED as
instructed, so it will not silently reacquire a resource after this checkpoint.
Use fresh Yip leases for the next implementation/build phase.

Implementation and evidence checkpoint: `12af4d53` on `codex/astra`; this is
not a landing into Main. Normal hooks pass. The new pointer harness is declared
in the boot-banner mirror registry, and generated views were rendered after
adding the new source files to the index. The separate authority/settings drafts
remain outside the checkpoint and still match the saved stash bytes.

## HI-1a typed protocol checkpoint

All 148 libhalcyon tests and the independent C encoder's twenty frozen wire
vectors pass on Linux/aarch64 (`work/hi1a-pi-all.log`). Initial optional rustfmt
invocation on Pi found no formatter and stopped before testing; the corrected
run passed, and local rustfmt changed whitespace only. Pi was released.
The receiver's allowance is supplied by its future owner; aggregate accounting,
replay, ownership/focus checks and storage are not implemented by this codec.
Source review remains single-agent, not an independent adversarial audit.

The existing Halcyon session is a declared Tapestry session connection, not a
kernel console-renderer peer. Focus integration must authenticate that exact
declared connection and its hosted leaves, rather than require the unrelated
console-renderer flag or accept any same-principal client. PTY foreground changes
also need the approved ordered bridge; periodic pgrp sampling is insufficient.

## HI-1b bounded storage checkpoint

`usr/halcyond/src/clipboard.rs` supplies pure storage, not a live service. It
bounds current/staged/pinned payloads at 5 MiB, checks exact owners and session
generations, and separates prepare from admission completion. Reads pin before
the check; commit validates/freezes before the check and publishes without
allocation. Stale tickets cannot revive cancelled work. Absolute and idle expiry
use a next-deadline API for event-loop integration. The complete connection and
metadata ledger remains pending with the broker.

The initial Pi compile lacked this isolated checkout's IBM Plex fixture files;
no tests ran in that attempt (`work/hi1b-pi-tests.log`). After copying the pristine
fixtures into the isolated directory, 334 Halcyon tests passed. A ninth storage
test then added the deadline wakeup/refusal checks; final evidence is recorded
below. No shared Pi checkout or paired boot artifact was changed.

Foreground integration is still under review: kaua-term's existing wire has no
explicit foreground-owner notification, and ut's job-control path currently
ignores set-foreground errors. Main has been notified before any edits there.
The bridge must acknowledge actual handovers; terminal output and sampled pgrp
are not substitutes for the approved ownership contract.

Final storage validation: 335/335 Halcyon library tests pass on Linux/aarch64
(`work/hi1b-pi-deadline-fixed.log`), including nine storage tests. The preceding
335-test run failed the new deadline fixture because it supplied time 150 after
time 200; regressing time correctly expired the write. Reordering the fixture
timestamps fixes the test without weakening expiry. Failure evidence remains
`work/hi1b-pi-final.log`. Pi is released, no VM was started.

## Terminal ownership scope decision pending

Source tracing found that `pts_tty_set_fg` permits any controlling-session member
to change foreground group. A shell-only notification can therefore leave the
broker's controller record stale; independently sampling GET_FG does not make it
current at Tapestry admission. The existing terminal host also does not request
a seal at spawn. No terminal clipboard endpoint has been exposed.

`HALCYON-INTERACTION-PTY-REVIEW.md` records the source-derived counterexample,
Plan 9/POSIX/Wayland/Fuchsia/Genode prior art, and two viable directions: expand
the kernel pts seam for lifetime-bound ownership observation/admission with a
sealed host, or defer terminal clients and continue graphical clients first.
The operator has been asked because the approved design excluded new kernel IPC
mechanisms. This is a proposed scope change, not ratification or code. Main and
Aux have been notified on Yip; no existing authority drafts were changed.

Current source checkpoints are `6e596d19` (typed HIN1 protocol) and `cb02b748`
(pure storage), both on `codex/astra`, with normal hooks passing. Neither is a
Main landing or a live clipboard. No resource lease is held. The earlier pointer
heartbeat remains paused; it is not a background worker for this new scope.

### Scope approved

The operator selected "Expand to kernel-backed ownership (recommended)".
Continue with the narrow pts observation/admission seam, sealed terminal host
and preserved ordinary job control. No further scope permission is needed for
that direction. Pin the concrete ABI, process/pts lock order, readiness and
revocation lifecycle before implementing its consumers; coordinate kernel
surfaces with Main/Aux. The pending-decision paragraphs above describe the
preceding checkpoint, not the current authorization.

Concrete contract: `HALCYON-INTERACTION-PTY-ABI.md` reserves SYS_PTY_REGISTER
suboperations 16..21, an 80-byte state record and 24-byte ACK/CHECK input. No
new syscall number; Main's pending 126 remains his. Aux agreed Control subtag 7
for the host binding announcement (his ScreenErased is 6). His Yip turn 20
requires taking the newly cleared aux-3 tip after H3+C's sabotage/SMP evidence;
that SHA is not announced yet. Main's stable tip is 13607e58 (docs only). Keep
proc lifecycle changes pending that base; ABI/pure source preparation can proceed.

### Terminal ownership ABI checkpoint

The scope contract is committed as `8d59b072`. All three ABI mirrors now reserve
operations 16..21 and the 80/24-byte records. Compiled kernel C, libt C and Rust
fixtures match a literal 200-byte oracle on Linux/AArch64
(`work/hi1-pty-abi-pi-headers.log`). The first attempt failed before compilation
because the isolated Pi staging directory lacked kernel headers; source headers
were copied and the successful rerun retained separately. Pi was released.
No kernel operations or lifecycle hooks are implemented yet.

Self-review corrected the registration path: Halcyon is not a kernel binding
role, so it cannot read STATE. It sends its actual child PID with the binding
locator to Tapestry over the declared session connection. Tapestry reads STATE
as the observer and confirms that exact host before acknowledging registration.
This keeps the direct role gate intact. Binding IDs are also explicitly capped
at INT64_MAX to keep success distinct from negative errno results.


ABI source checkpoint: `b730a990`, on Astra only, with normal hooks passing.
The commit hook required the dispatch dossier as well as the ABI dossier;
both now describe the reservation accurately and no bypass was used. All four
preserved draft files were compared again with stash
`4f983db5dfc7aae852aa9debc8ebd9e90d73e1a5` and are byte-identical.

The contract now maps the exact existing source hooks and adds the necessary
post-unlock wake reference, bounded in-progress WATCH reservation, and
read-copyout recovery rules. These are implementation obligations, not completed
kernel behavior. Aux was asked for the cleared base on Yip 0108 turn 23; none
has been announced at this checkpoint. No resource lease or VM is held, and
no background automation was restarted for this new dependency.

## September 25: kernel ownership implementation

Aux cleared `0cb5b2443dce`; Astra integrated that exact base as `c252a7f3`
with normal hooks. The earlier waiting-for-base statements are historical.
SYS_PTY_REGISTER suboperations 16..21 now implement master/observer binding,
role-bound state and bounded watch Spoors, acknowledgement and fresh admission.
The combined check holds process lifecycle before pts. Successful foreground
changes invalidate old epochs; nominated membership/image changes do too.
Binder/observer exec/death and terminal teardown retire bindings before their
state can be reused. Watch allocation is outside locks, and reservations and
wake pins retain retired pool entries until every borrower is gone.

Three successive QEMU build/boot checks pass all 1698 registered kernel tests;
the last includes actual process exit/reap and actual image replacement before
exit. These new assertions extend existing pts entries because the separate
`test.c` authority draft is preserved. Logs: `work/hi1-kernel-{tests,refined,lifecycle}-build.log`,
`work/hi1-kernel-boot-first.log`, `work/hi1-kernel-{refined,lifecycle}-boot.log`.
The lean production compile also passes. External Alpine/clade fixture rows
skip explicitly; they are not coverage.

The existing pty/pty_stop clean and liveness configurations pass. Their six
mutants violate the expected named invariant/property. All four poll clean
configurations and seven named mutants pass the existing checker. Logs are in
`work/hi1-models/`, with the original and corrected harness summaries retained.
The local checker initially expected an invariant instead of a temporal-property
failure, then used the wrong TLC message spelling; the model itself consistently
reported `DeathWinsOverJobStop` as expected. The corrected checker matches that
exact name. No new model coverage is implied.

Self-review corrected several implementation details: epoch advancement on a
nominated process's image/group change prevents an old ACK reviving admission;
watch reads copy bytes without assuming destination alignment; generic navigation
clones cannot operate or release the original watcher reservation; malformed
high bits in pts IDs are refused before narrowing. The ENOSPC named by the design
was absent from the kernel registry; it is now pinned at POSIX 28 with Rust's
`NoSpace` conversion and display. The standalone native Rust mapping/sentinel
checks pass (`work/hi1-errno.log`). Review remains single-agent.

Still required before claiming this kernel checkpoint qualified: the complete
SMP/UBSan matrix, concurrent close/unregister/retirement stress, allocation and
counter-exhaustion cases, and actual syscall-front/usercopy integration. Before
exposing the clipboard: sealed host spawn, Control tag 7 (Aux owns tag 6),
authenticated host/session/Tapestry registration, matched focus admissions,
watcher-driven revocation, full broker accounting/cancellation and Nora/ut/Boosty
consumers. No live clipboard endpoint, new mode widget or new UI capture is
claimed by this implementation checkpoint.

The four authority/settings drafts remain byte-identical to
`work/hi1-sep25-preserved/`. After the Aux merge their two test files intentionally
differ from HEAD. `work/hi1-build.py` temporarily substitutes the index test files
for a build and restores the draft bytes in `finally`; use that preservation
pattern for all further build/render operations. Never stage those four files.

Five deliberate source regressions each produce their exact named FAIL:
unsealed BIND, binder-side nomination, delayed ACK after foreground change,
missing exec retirement, and missing death retirement. Evidence is in
`work/hi1-negative/` and `work/hi1-negative-resumed-summary.log`. The failing
fixtures short-circuit cleanup, and those negative boots subsequently reach the
harness timeout; their verdict is the named assertion, not a completed boot.
The original runner refused its first mutation because indentation did not match;
no mutant ran in that attempt. It restored and rebuilt the canonical source.
After all five actual mutations, the canonical rebuild/boot passes again.

A final build/boot after adding syscall malformed-operand/private-op refusal and
noncanonical pts-ID tests passes 1698/1698 (`work/hi1-kernel-final-{build,boot,uart}.log`).
The three compiled ABI mirrors also pass on this Mac using AArch64 ELF C objects
and native Rust (`work/hi1-pty-abi-mac.log`). Source review is recorded in
`HALCYON-INTERACTION-KERNEL-REVIEW.md`. Vault render/lint passes with no failures.
All these checks remain narrower than the still-required SMP and live-client work.

Source checkpoint: `97bf1077` on `codex/astra`, normal hooks passed. Mac was
released after 28 minutes. Re-requesting it for the full matrix returned WAITING,
position 3 behind Aux/Main; that is not permission to build. No Astra lease is
held, and the pointer heartbeat stays paused. Next resource command:
`yip hold mac 'HI-1 ownership SMP/UBSan matrix and remaining kernel qualification' --for 45m --wait 1s`.
This final pickup paragraph is a documentation-only working-tree update after the
checkpoint. Preserve it along with the four separate draft files.

## September 25: expanded qualification in progress

Tracked test defect HI1-Q1: the first expanded boot failed the native BIND
positive case (1697/1698). The new fixture reused pts_make_conn, which sets
server_stripes to zero; that helper is adequate for registry-only tests but
cannot represent a posted observer service. The frontend correctly refused it.
Fix the new fixture to provide the actual poster incarnation, then rerun the
whole boot. Evidence retained in work/hi1-qualification-{build,boot,uart}.log.
The concurrent retirement and counter-boundary assertions passed in that boot.

HI1-Q1 is fixed: the fixture now creates each SrvConn with its actual poster
stripes. Corrected Clang build and full QEMU boot PASS, 1698/1698, including the
native transport fronts, actual usercopy faults, WATCH handle-table failure and
retry, 256 concurrent retirement/unregister/last-close/rebind iterations, and
ID/epoch/revision exhaustion. Logs: work/hi1-qualification-corrected-{build,boot,uart}.log.
The first failed boot completed its remaining tests rather than leaking fixtures.
The old syscall-gate test's duplicate handle_table_alloc was also removed; proc_alloc
already supplies the table. No production behavior was changed by these test additions.

Before Mac availability, GCC/AArch64 syntax checks passed with and without
KERNEL_TESTS on Pi in /home/cora/projects/thylacine-astra-hi1-check; this was a
separate acquired/released lease, with no shared checkout or paired boot artifacts
modified. Evidence: work/hi1-pi-syntax-final.log (the missing-header staging failure
is retained separately). It is syntax evidence only. Mac was acquired through Yip
and released after the focused corrected build/boot. The authority drafts remain
byte-identical. Repeated SMP/UBSan, full production and positive EL0 workflows are
still owed. No new graphical UI or clipboard endpoint is delivered here.

The expanded regression checkpoint is 5ad9ad27 (normal hooks). A subsequent
45-minute Mac lease runs the complete ci-smp-gate matrix against images built
from that checkpoint, with both separate test drafts substituted from the index
and restored in the runner's finally block. Runner: work/hi1-matrix.py; log:
work/hi1-smp-matrix.log. It releases Mac on exit. Do not build/rebake these images
while the gate runs. HALCYON_SESSION=1, HALCYON_PROFILE=instrument, GOROOT=0,
MKFS_PRESERVE=0; omitted external toolchain fixtures are not coverage.

While those fixed images run, the native Rust pty_observer adapter is prepared
separately. BindingId is a checked locator, never a credential, and unbind is
explicit. Watch owns its read-only fd, integrates with PollSet and distinguishes
retirement from WouldBlock. The isolated AArch64 cargo check passes in
work/hi1-client-check (log work/hi1-client-check.log). The full matrix images do
not include this later library source. No application uses the adapter yet, and
positive EL0 transfers remain part of the live integration gate.

Halcyon's SessionTile spawn now sets T_SPAWN_PERM_SEAL explicitly; ordinary
slave-side children retain their default unsealed spawn. Isolated AArch64 checks
of libthyla-rs and halcyond pass (work/hi1-host-check.log). A new optional
kaua-term-probe --observer mode and tools/interactive/pty-observer.exp prepare
positive EL0 STATE and watcher coverage using real ptyfs/Tapestry services. The
probe supervises a sealed child, which verifies its ordinary child is unsealed.
It still needs its actual interactive run after the fixed-image matrix.
The initial probe compile caught a PollEvent/tuple mismatch and the HUP constant
name; these were corrected. An attempted root-directory cargo check failed to
find the vendored dlmalloc because the usr/.cargo configuration was not loaded;
logs are preserved. Use the usr working directory for the native checks.

The corrected probe check passes from usr/ using the vendored configuration:
work/hi1-observer-probe-native-check.log. The native probe remains unrun until
the image is rebuilt after the matrix. Aux was asked for the cleared TC-1a SHA
before Control-7 edits, retaining his wire/lib/tile ownership and tag-6 reservation.

Tracked integration constraint HI1-Q2: expanding PanePlaceServer's current two
connections to the approved 32 controller + 2 media + 4 handshake slots cannot
simply retain push_fds into Halcyon's main poll. In the design's upper bound,
32 terminal up-pipes + 38 service connections + listener + EventRing = 72 fds,
before pending terminal writes, above kernel POLL_MAX_NFDS=64. The current
session loop only caps down-write entries after appending all service fds.
No live expanded service exists yet, so this is an integration design constraint,
not a measured failure of the current two-connection service. Do not enable new
slots with a timer fallback or silently lower the approved capacity.

Next implementation must specify a bounded userspace transport worker (existing
poll/thread/pipe facilities) feeding the ordered UI loop, or another verified
aggregation mechanism. The recommended worker owns transport readiness only;
UI-thread clipboard ownership, Tapestry admission and revocation ordering remain
unchanged. Move request buffers through bounded queues without duplicating the
connection input/output allowance; count queue metadata and credits explicitly,
and prove wake, cancellation and shutdown/join behavior. Tapestry's own added
32 watcher fds fit its separate poll budget (two listeners + at most eight total
connections + 32 watchers = 42). No kernel poll-limit change is authorized or
implemented by this note. The operator was informed of this architectural issue.

## Complete repeated kernel matrix

The full ci-smp-gate finished with 50/50 PASS: default smp1/4/8 and UBSan
smp4/8, ten boots per row, zero corruption/external-kill/inject-miss/timing/other
in every row. Log: work/hi1-smp-matrix.log. The matrix used kernel checkpoint
5ad9ad27 and the previously baked userspace, before the later observer-wrapper
source; it is not runtime evidence for that adapter. The runner released Mac
after 32 minutes and restored both test drafts; all four protected files were
compared again and match exactly. A separate 20-minute Mac lease now runs the
production shape and positive native observer scenario via work/hi1-production.py.

## Production image and native observer checkpoint

The separate production runner completed successfully and released Mac after two
minutes. `tools/check-production.sh --all` PASS: lean joey, lean loginnable joey,
release/KASLR/hardened kernel and userspace, fresh paired ramfs/pool, and production
boot authentication for both development accounts. llvm-nm finds none of the three
KERNEL_TESTS fixture symbols in the production kernel. Logs are
work/hi1-production.log, work/hi1-production-symbols.log and
work/hi1-native-prodcheck.boot.log; full build log is build/prodcheck.full.log.

The rebuilt production image passes the new pty-observer interactive scenario
under HVF (one attempt, five seconds). A real sealed EL0 process mints a PTY,
opens the actual Tapestry service, binds, closes that temporary observer connection,
and exercises STATE, WATCH, poll readiness/consumption, duplicate-watch refusal,
last-watch closure/reopen, UNBIND, HUP/EOF and stale-ID refusal. Binder ACK/CHECK
are refused. The supervisor waits for successful child exit before printing PASS;
its ordinary child also proves seals were not inherited. The enclosing shell
still runs a pipeline after the probe. This verifies native BIND/STATE/WATCH/UNBIND
and ACK/CHECK role refusal; positive observer ACK/CHECK remains owed through the
live Tapestry integration. Logs: work/hi1-observer-native-runtime.log and
work/hi1-native-ls-ci-pty-observer.{log,steps}; accelerator evidence is copied to
work/hi1-native-ls-ci-timings.tsv.

All four protected drafts were compared again and match exactly. The current
build artifacts are PRODUCTION, HALCYON_SESSION=0; rebuild an appropriate image
before any boot-test or graphical gate. No Mac/Pi lease or Astra VM is left running.
The host spawn seal is compiled but has not yet been exercised through a Halcyon
tile launch; the native probe exercises the same spawn primitive independently.
No clipboard endpoint or mode widget is claimed, and no new UI screenshot exists.
Single-agent self-review covered typed pointer lifetimes, descriptor ownership,
explicit revocation, reserved roles, cleanup and probe success publication.

## Next source step while Mac is leased by Aux

HI1-Q2's concrete implementation review is in HALCYON-INTERACTION-READINESS.md.
The narrower recommendation aggregates readiness only: one bounded worker,
40-fd maximum, one UI wake descriptor, all protocol/admission/buffer ownership
on the UI thread. It explicitly retains the current terminal-write overflow
fallback and claims no new idle guarantee. Short-write retention, native worker
join/rollback, descriptor generation and wake-latch proofs precede activation.
No worker or expanded endpoint has been implemented. Aux still has no cleared
TC-1a SHA as of Yip 0108 turn 29, so Control-7 wire/lib/tile integration waits.

Final native-client docs are prepared, including the Processes manual's host
seal explanation. Manual checking passes for all eight installed sections. Vault render/lint
passes with zero failures and two existing warnings (sub-kernel-caps line citation,
48 stale dossiers). Mac was acquired for these checks and normal commit hooks;
no hook is bypassed. Current production artifacts precede
that manual paragraph and must be rebaked before claiming it is installed.


The first native-client commit was correctly refused by staged Vault lint:
view-code-coverage was rendered before the new files entered the Git index.
The renderer uses git ls-files, so the newly staged source changed its census.
Evidence: work/hi1-observer-commit.log. Re-render after staging the new source,
co-stage generated views, and retry normal hooks. All four drafts were restored
and Mac released on this failure; Astra is queued behind Main for the short retry.
This is a documentation checkpoint failure, not a failed production/native test.


## HI1-R1: readiness runtime qualification interrupted by boot failure

The first isolated Pi runtime image became extinct before login, so the new
worker probe did not run. Track this boot failure before any further feature
work; cause is not yet established. Preserve work/hi1-readiness-pi-runtime-first.log
and the isolated runtime attempt artifacts. The image used the preceding
production kernel and paired pool/ramfs, with only the probe ELF replaced in a
separate ramfs copy; compare an unchanged control image before attributing cause.

HI1-R1's first cause is established: missing baked snapshot made pool_restore
return without creating the per-attempt pool, although run_attempt always exports
that slot path. The unmodified control reproduced ENODEV and no block device.
The repaired fixture path passes its missing/coherent/stale snapshot, opt-out,
retry and partial-copy tests, and the next VM sees the actual 64 MiB pool.
That boot now reaches the backend and fails with STM_EBACKEND (-207), before
login. Track the second failure as HI1-R2. Linux QEMU advertises legacy MMIO by
default, and the boot also logs LegacyDevice for netdev; verify transport version
with unchanged artifacts rather than attributing the backend failure yet.

HI1-R2 is established as an emulator device-contract mismatch: Linux QEMU's
virtio-mmio force-legacy default is on; Stratum's backend explicitly refuses
version != 2 at initialization, returning STM_EBACKEND. Adding the modern
transport property to unchanged artifacts made the readiness probe PASS in KVM.
The launcher now pins that requirement on all hosts, with no guest-driver change.
The missing-pool fixture repair also passes its regression cases.

During negative-control qualification, the readiness scenario matched the FAIL
prefix and killed QEMU before the full reason reached its log. This truncated
the expected foreign-worker-token diagnostic and the outer verifier correctly
refused to count it. Track HI1-R3: match the entire failure line through its
newline, then rerun named controls and the restored canonical image. Preserve
the first truncated evidence in work/hi1-worker-mutant-owner-console.log.


## Standalone readiness worker qualification (September 25)

The new poll_worker native library is implemented, but not connected to Halcyon's
service loop. It owns bounded descriptor duplicates, one-shot interests and
worker/registration/arm identities, private coalesced notification pipes, a guarded
64 KiB stack and a kernel-confirmed join. File::try_clone uses existing syscall 12.
Compile-time bounds cover metadata, UI batch and owner; no protocol data or
clipboard decision is moved to the worker. The activated service still has only
two media connections. The approved expanded service remains unimplemented.

Cross-compilation and release linking passed on the leased Pi. The first probe
check found an i64/i32 timeout mismatch, corrected before runtime. Its isolated
source directory is /home/cora/projects/thylacine-astra-hi0; a fresh runtime
checkout is /home/cora/projects/thylacine-astra-hi1-runtime. The verified production
kernel and paired pool/ramfs were copied there, and a separate ramfs replaces ONLY
kaua-term-probe. The original pair and kernel hashes stayed unchanged. This is
native adapter evidence against the production kernel, not a new full-image bake.

The final native readiness scenario PASS in KVM: 39 live service slots,
63-slot construction, already-ready sources, one-shot disarming, re-arm, independent
peers, 64 descriptor close/reuse cycles, cross-worker token refusal, joined shutdown,
and setup rollback after exhausting handles with only three slots available.
The shell runs a pipeline afterward. An earlier clean pass, two named mutants
(disarming removed / worker-ID check removed), restored clean pass, and final
formatted/allocation-asserted source pass establish the controlled sequence.
Mutants fail on their specific complete diagnostics, without kernel extinction.
Self-review caught and fixed cross-worker token collision before activation.

Evidence: work/hi1-readiness-final-{build,runtime,console}.log,
work/hi1-readiness-variants-complete-lines.log, and
work/hi1-readiness-{canonical,mutant-repeat,mutant-owner,restored}/ containing source,
ELF, image digests, build and console logs. The initial failed compilation,
boot/control failures, and truncated mutant diagnostic are retained separately.
HI1-R1/R2/R3 are resolved by the pool fixture, explicit modern MMIO transport,
and complete-line matcher fixes. tools/test-ci-pool.sh passes on both Linux and
macOS. No new visual UI or screenshot is claimed.

Before connecting and activating the persistent service, still owe deterministic
adversarial wake/rearm schedules, remaining allocation/dup/spawn failure injections,
short-write response retention and the full 38-connection IPC/admission ledger.
Then integrate Halcyon's service loop and host/Tapestry control flow; Aux's
TC-1a-cleared SHA still precedes Control-7 wire/lib/tile edits. This checkpoint
is single-agent implementation/self-review, not an independent audit.


## HI1-R4: accepted media service can block the compositor

Source inspection after b2ce61a5 found that paneplace assumes nonblocking server
I/O without setting CNONBLOCK. devsrv_write now uses
srvconn_server_send_blocking unless the accepted Spoor is marked nonblocking;
byte-mode server reads can block too. A stalled reply reader can therefore park
the UI. This also invalidates the readiness review's claim that the default
server endpoint supplies nonblocking I/O. Fix before service activation: mark
every accepted connection nonblocking, retain short writes/WouldBlock, and
exercise stalled-reader progress and buffered-frame continuation. No failure
has yet been reproduced at runtime; this is a source-established blocking path.


## HI1-R5: first service probe hit SAK before pending request

The first service-wire native run did not execute the probe: after the test
matched imperium's `as pid` prefix and immediately sent BREAK, Corvus displayed
`nothing pending`. Preserve work/hi1-service-runtime-first.log and its console.
Determine the request/arming order and synchronize the test with a real armed
state rather than treating this as a timing flake. Compilation issues in the
first adapter/probe builds were corrected; both release binaries now link.

HI1-R5 is a fixture mismatch, not an established arming race. Corvus dispatches
the request before acknowledging the final Twrite. The lean joey provisions
login accounts but no imperium clearance/key; `imperium --list` lists only the
automatic JIT tier. A control run without BREAK confirms `imperium: not eligible
for the imperium level` (work/hi1-service-fixture.log). The first diagnostic
incorrectly expected zero eligible levels and failed on that assertion; its
log is retained as work/hi1-service-fixture-first.log. The gate now requires
the actual imperium enrollment before requesting SAK. A separate isolated
hi1-service-runtime copies the September 24 CI ramfs and matching pristine pool
(key snapshot compared equal), plus the already-qualified production kernel.
Only its probe ELF is replaced; original production/CI sources remain unchanged.


## HI1-R6: native service probe setup refused after enrollment

The corrected isolated fixture reaches successful POST_SERVICE conferred, but
the probe's generic open/post/accept setup check fails. Preserve the enrolled
run and add operation-specific errno diagnostics before inferring a cause. The
CI-session-on attempt was stopped through its own QMP socket after it proved
that fixture launches graphical login; the final fixture uses the original
production key/pool/config with only the existing CI joey and new probe replaced.

HI1-R6 is the probe supplying POSIX mode bits to a service POST. Its diagnostic
reports `post byte service returned -22`; sys_srv_post_perm_ok explicitly
permits only DMSRV transport bits. Removed the erroneous 0600, retaining the
existing scope/principal/TCB-dial gates. No production kernel change is needed.


## HI1-R7: readiness duplication conflicts with /srv ownership

After setup correction the actual SrvConn pump reaches its first readiness
registration and fails: `watch blocked writer`. Source confirms
handle_dup_common refuses every devsrv Spoor and KObj_Srv (NoSrvSpoorDup /
SrvHandlesAtOrigin). Pipe-only qualification did not cover the intended service
handle class. Preserve work/hi1-service-runtime-canonical.log. Do not weaken the
kernel alias/identity contract. Add explicit owned registration: consume a File
into the worker, borrow its raw descriptor only during a closure under exclusive
owner access, release the state mutex before I/O, and retain the owned descriptor
until removal is observed after poll. This adds no allocation or kernel ABI.
The existing duplicated registration remains useful for transferable sources.


## HI1-R8: combined probe assumed listener-close unposts

The owned-watch transport checks now reach completion, then the second, actual
media adapter POST fails. The probe assumed dropping a listener frees its
service. KObj_Srv release is intentionally a no-op: service lifetime is the
poster Proc, and this checkout still has a 16-slot registry. Run the standalone
transport portion in a child and join its exit before posting the media adapter;
this honors real registry lifetime and permits cap-slot recycling. Retain the
failed combined log; a passing rerun must still prove the actual media path.

The poster-process split allows the media POST. Its first clients then fail
before accept: the test incorrectly tried a flat /srv/service/token/place open.
The real view client first opens /srv/service (instantiating its kernel 9P
client), then opens token/place relative to that handle. Correct the probe to
use this existing contract, and retain work/hi1-service-media-open-first.log.
This is HI1-R9, a test-client setup error, not a service transport verdict.


## Nonblocking media transport and owned /srv watches (September 25)

HI1-R4 is repaired in both console and session adapters: accepted endpoints must
successfully enable nonblocking mode before Conn publication. Shared servicewire
retains one reply buffer/offset across short writes and EAGAIN, dispatches each
request once, caps each turn at eight frames and 64 KiB I/O, and observes a shared
two-millisecond service-pass deadline. Connection order rotates. Complete buffered
frames explicitly keep the UI runnable; partial input/blocked output wait on
READ/WRITE without timer polling. Conn/server handles close on Drop; registry
unposting remains process-lifetime, not handle-lifetime. Media capacity stays 1/2.

HI1-R7 changes the internal worker adapter, preserving the kernel NoSrvSpoorDup
contract. register_owned consumes a File with no duplication/allocation. with_fd
borrows it under exclusive access to the owner, after releasing the state lock;
remove/shutdown cannot run during that closure, and the worker never closes a
live slot. Retired IDs refuse I/O. An owned accepted endpoint is closed after
kernel-confirmed worker join. Transferable-source register still uses SYS_DUP.

The final service-wire native gate PASS on the isolated Pi/KVM: explicit
POST_SERVICE conferred; full real SrvConn reply ring; unrelated peer progresses;
17-byte drain creates exact short-write credit; readiness wakes then disarms;
five 32 KiB replies arrive with exact ordered bytes and no duplicate dispatch;
owned listener/connection retirement and join; then the production PanePlaceServer
source handles two child processes through real kernel 9P clients, each uploading
a 256x256 image whose ID, target leaf and every ARGB pixel are checked. Both
children exit successfully and a shell pipeline runs afterward. This compiles
the actual adapter into the probe; it is not a graphical image/rendering test.

The isolated fixture is /home/cora/projects/thylacine-astra-hi1-service-runtime.
Its production kernel, original paired production ramfs/pool/key/config are
unchanged; the separate runtime ramfs replaces only kaua-term-probe and the
previously-built CI joey, needed for test enrollment. The original CI session-on
pair is preserved under work/ci-session-on-base. These fixture differences and
failed runs are recorded in HI1-R5/R6/R8/R9 above; no passing claim is drawn from
them. Final native evidence is work/hi1-service-complete-runtime.log plus the
console and artifact digests under work/hi1-service-evidence/. All 341 Halcyon
host tests pass. The lost-offset and suppressed-buffered-work mutants each fail
their intended named test; all six restored pump tests pass. Both final native
release binaries link, and the existing native readiness gate passes again after
the owned-registration refactor (9 seconds). The final service gate takes 43
seconds. final-provenance.txt compares the original production and service base
kernel, ramfs and pool byte-for-byte and checks that only joey and the probe differ
in the runtime ramfs. No kernel source changed in this checkpoint; the earlier
50-boot matrix was not repeated. Pi is released. Normal Vault render/lint and
commit hooks await the Mac lease; the source is not yet committed or on Main.

Still owed: readiness failure/interleaving gates, full 38-slot admission/IPC
ledger, connection of the worker to Halcyon, Tapestry/host Control-7 admission,
clipboard clients and visible modes. Fatal worker failure after posting cannot
be handled by merely closing a listener; before activation verify compositor
exit and session recovery. Aux has not supplied a cleared TC-1a SHA. No new
screenshot or live clipboard is claimed. This remains single-agent self-review.

### Pending commit pickup

The 24 source/prose paths are staged. work/hi1-service-staged-manifest.json records
the exact base and hashes. The separate heartbeat
finish-hi-1-transport-checkpoint-after-yip-lease runs every five minutes to maintain
the Mac queue and finish this checkpoint; the old pointer heartbeat remains paused.
Run python3 work/hi1-service-commit.py from Astra: WAITING/exit 75 only refreshes
queue position. Successful hold permits render/lint and normal git hooks; finally
restores the four protected drafts and releases Mac even on failure. The script
refuses changed source/index/base rather than committing unrelated work. Successful
commit writes work/hi1-service-committed.json; verify it and pause the heartbeat.
Do not re-run the completed native/host gates solely because the lease was delayed.
The runner's post-acquisition failure requires inspection before a retry, especially
if render has staged generated views. Do not bypass the hooks or reset any drafts.


### HI1-R10: checkpoint render refused a malformed Record link

The first Mac slot reached Quaestor render, which found a dangling combined
wikilink in the interaction arc. The source edit had unintentionally changed
both the chunks frontmatter and an existing body link. Restore that body link
exactly, preserving the append-only Record contract; the new chunk stays in
frontmatter and the appended transport section. The failed render log is retained
as work/hi1-service-vault-render-first.log. Generated views remain unstaged until
the corrected render/lint passes. The lease was released and all four protected
drafts restored byte-for-byte. No source or runtime test result changed.


### Transport checkpoint committed (September 25, 11:27 UTC)

4feaaece commits the media transport repair, owned readiness API, native probe,
qualification evidence and Vault updates on codex/astra. The corrected Quaestor
render, lint and normal staged commit hook pass: 1349 notes, zero failures, two
existing warnings (sub-kernel-caps line citation and stale dossiers). HI1-R10 is
resolved. All four separate authority drafts remain byte-identical and excluded
from the commit. The Mac lease was released after the hook completed.

The pending-commit instructions above are historical: the transport heartbeat
is now paused, as is the earlier pointer heartbeat. Do not rerun its manifest
runner against the newer HEAD. Completed runtime/host tests were not repeated.
The source is not merged into Main. The worker-to-compositor connection,
remaining readiness failure/interleaving checks, full admission ledger,
Tapestry/host admission and clipboard/modal clients remain activation work;
no new graphical qualification or screenshot is claimed.

### HI1-R11: controlled retirement gate reports descriptor not closed

The first opt-in native readiness qualification reaches the retirement schedule
and fails at `retired fd not closed`. Preserve the first runtime/console before
changing either test or implementation. The earlier readiness probe checked a
positive writer poll result, while this new test requires POLLHUP specifically;
verify the pipe's writer-end event contract and actual returned bits first.

HI1-R11 is a test assertion error: kernel/pipe.c pipe_revents_locked reports
POLLERR on the writer when its last reader closes, and POLLHUP on the reader
when its last writer closes. Correct the writer assertion to require POLLERR;
the prior zero-event assertion still establishes that close cannot occur while
the worker is paused with an old poll result. No worker change is indicated.

### HI1-R12: opt-in gates would run against ordinary images

Self-review found that the interactive runner enumerates every .exp file. The
new qualification scenarios require a nondefault probe feature and would fail
against a normal image. Add an explicit host-side opt-in guard with exit 77,
never PASS, before boot. The qualification runs must set that guard and still
require the exact guest PASS marker; a wrong image cannot pass by skipping.

### HI1-R13: posted-failure probe child readiness absent

The first native service-readiness-failure run fails at `failure server not
ready` in its second (poll-failure) child, after the first registration-failure
exit/repost checks succeeded. Preserve the first logs and inspect child exit
status and fixture registry capacity before changing timing. This is unresolved
until the actual refusal is identified; no posted-failure PASS is claimed.

HI1-R13 is a fixture lifetime error, repeating the registry lesson from HI1-R6:
the parent reposted the first service and dropped its local server, but retained
the registry entry until parent exit. The diagnostic child reports `failure
post disposition`; the next post was refused. Reposting in a short-lived child
(and waiting for its exit and inaccessible name) releases that fixture capacity.
With that correction the same before-post, published-registration, worker-poll
failure and repost checks pass, followed by the live shell pipeline. No kernel
registry size or lifetime was changed to make the test pass. The first and
diagnostic failed logs remain alongside the final run.

### September 25 session readiness checkpoint (in progress)

The existing two-connection PanePlaceServer now transfers its listener/endpoints
to PollWorker and appends one notification fd to the session UI poll. Parsing,
peer checks and image handling remain on the UI thread. Listener admission uses
free_slots: retired registrations consume capacity until the previous poll is
finished; reclamation sends a wake. Buffered complete frames remain runnable
without arming another read edge. The worker's 72 KiB reservation is explicitly
charged against the image residual. Console media retains direct polling.

Worker construction and connection metadata allocation precede POST. A failure
before publication leaves media unavailable; failure after publication propagates
through PostError::Published or service Err and ends the posting compositor. The
new native child test proves process teardown/unpost/repost, not Warden recovery
or actual graphical session failure. Those recovery checks remain open.

Native service-wire PASS: two waves of two 256x256 routed uploads, all pixel
bytes verified, clean child exits, one UI service descriptor and a quiet wait
between waves. QEMU/KVM ls-halcyon-session-media PASS (96 seconds) on an isolated
paired CI fixture replacing only halcyond: inline view, Gallery/zoom/return,
trusted takeover/resume, JPEG and manual gallery/history. The gate uses the
legacy Ctrl+Alt+Delete chord; this is not a new F10 qualification. Screenshot
and provenance files are in work/hi1-wired-graphics-evidence/.

Aux's TC-1a 1cc9a300 is now cleared (Yip 0108 turn 31). Main is integrating that
exact SHA and running its gates. TC-1b remains uncleared: transcript/select/tile/
grid/railset/help/inlinecache, named session/main history regions, Tapestry chords/
server and libtapestry contract text stay reserved. This checkpoint changes none
of those regions. Keep source based on 27155f72 until the cleared Main merge is
announced and this checkpoint has a normal-hook commit.

Final opt-in readiness qualification passes after the complete source changes.
The three final mutants fail their exact intended diagnostics: removing arm
ticket validation -> `old poll result acknowledged new arm`; clearing a slot in
remove -> `retiring capacity published early`; omitting stack detach ->
`constructor rollback retained stack mapping`. Restored canonical gate passes.
The tests cover controlled before/after-poll rearm, drain/wake, deferred handle
close and eight acquisition rollback boundaries (including live-context count,
actual fd exhaustion/recovery and unmapped-stack refusal). They do not prove
every possible concurrent schedule. The original kernel and paired ramfs/pool
remain byte-identical throughout the mutant sequence.

Final default Halcyon and probe release builds pass. Symbol/marker inspection
finds no qualification control in either ordinary binary, while the opt-in
probe contains the control STATE as a positive check. Both qualification
harnesses return SKIP 77 before boot without the fixture flag (HI1-R12 resolved).
The ordinary native readiness gate passes again. The older 341 pure host tests
and kernel/SMP evidence are not rerun for unchanged pure/kernel sources.

The final rebuilt ordinary binary also passes the graphical session-media gate
(97 seconds). Its Halcyon SHA-256 is
39d1105468a8e25799e3862ebe821437f7c2e988383f1ed549bf581eb936a9b3.
The final ordinary readiness gate passes in 9 seconds. Final source digests,
build logs, feature-isolation check, opt-in canonical/mutant/restored evidence,
service/failure logs and final graphical screenshots are retained under
work/hi1-session-evidence/. The first graphical evidence is preserved separately.
Pi was released after the runtime work; no VM or lease is left for the monitor.

Single-agent self-review checked owner/worker synchronization, borrowed-fd
lifetime, publication/rollback, listener capacity during retirement, buffered
continuation, fatal error propagation and cleanup. The current probe checks the
process-exit boundary; actual graphical compositor/login or Warden recovery on
failure remains owed. This is not an independent adversarial audit.

### Session readiness commit pickup

This is a new checkpoint after 27155f72, not the earlier transport runner. All
source/prose paths are staged and hashed in work/hi1-session-staged-manifest.json.
Run python3 work/hi1-session-commit.py from the Astra checkout. It verifies HEAD,
the exact staged bytes and all four protected drafts, requests a five-minute
Mac lease with a one-second wait, and only after acquisition renders/lints Vault
and commits through normal hooks. WAITING/exit 75 only refreshes the queue.
Finally restores the protected drafts and releases Mac, also after a failure.
The result is recorded in work/hi1-session-committed.json. If an acquired run
fails, inspect its log and any generated-view staging before retrying; changed
manifest/index/base requires reconciliation, never a blind overwrite.

The narrowly scoped session-readiness heartbeat maintains that queue and pauses
after the verified commit or on cancellation/changed-manifest reconciliation.
Keep the two older completed monitors paused. Do not rerun the completed native,
mutant or graphical checks without a relevant change. Announce the actual commit
and remaining activation limits through existing Main/Aux Yip calls. Do not
merge Main or start activation within this commit-only pickup. Remaining work:
full 38-connection/admission and kernel-resource ledger, Tapestry/host Control-7
path on the reconciled base, actual failure recovery, clipboard clients and
INS/NOR/VIS UI. No live clipboard or Main landing is claimed.

### September 25 connection pool checkpoint

`servicepool` is an allocation-free UI-owned capacity machine, with 32 controller,
two media and four unbound handshake reservations. A peer may have one handshake;
bound reservations require the adapter to verify owned live leaves first. One
controller excludes every other connection for that leaf. Failed promotion leaves
the handshake unchanged. Promotion frees handshake quota, allowing another owned
leaf from the same process. These APIs grant no clipboard/focus authority.

Connection identities increase without reuse; exhaustion refuses. Handshakes
expire at exactly two monotonic seconds and expose their nearest timer deadline.
Retirement preserves class capacity, peer exclusion and leaf exclusion until the
owner reports worker reclamation/close. Stale release cannot evict a replacement.
The pool owns no fd and never guesses when a worker has stopped borrowing one.
Metadata is compile-time bounded at 4 KiB. The declared connection buffer ceiling
plus clipboard storage is 7.375 MiB; this is NOT the complete active-service/kernel
allocation ledger. Fid/cache/buffer enforcement and fd/pipe/thread accounting are
still required before activation. No larger listener capacity is enabled here.

`libhalcyon::layout::MAX_PANES` now owns the existing value 32. Tapestry re-exports
it, and HIN1 MAX_CONTROLLERS derives from it with a u16 representability assertion.
There is no wire-value or tree-capacity change and no edit to reserved TC-1b code.

Single-agent self-review checks reservation rollback, deadline equality, identity
exhaustion, deferred reclamation and class/leaf isolation. 591 Linux/aarch64 host tests pass (348 Halcyon including seven new pool tests,
148 libhalcyon, 95 Tapestry). Three intended mutants fail their named checks:
duplicate peer handshakes, expiry one tick too late, and release before retirement.
Restored code passes the complete affected host suite. Evidence is retained in
work/hi1-pool-evidence/. This checkpoint adds no graphical behavior.

Guest release-library checks for Halcyon and Tapestry also pass (existing warnings
only). Pi was released after six minutes. The normal local Vault/hooks use the
operator's September 25 resource authorization; Main's outstanding lease is
neither changed nor released. No VM or graphical check was rerun for this pure
capacity checkpoint. The four separate drafts remain byte-identical.

The first normal commit was refused by the dossier gate: exporting servicepool
also changes lib.rs, owned by sub-halcyond. Updating that owning dossier resolves
the omission; the failed hook log is retained as commit-first.log. Protected
files were restored by finally even on that refusal.

### Main reconciliation (September 25, in progress)

Reconcile main 473cd0c0 (including cleared TC-1a 1cc9a300) after Astra 1f87fc69.
Main's 8c4cb7c8 has recorded default boot, Rust, TC-1a and 50-boot SMP evidence;
that evidence is upstream qualification, not this merged tree's result. All
source merged without textual conflicts. The overlapping syscall code retains
PTY suboperations 16..21 and adds Main's independent MAP_FILE syscall 126; its
ceiling still derives from the highest assigned number. Lifecycle invalidation
in proc.c and pts state are unchanged from the tested Astra implementation.

Documentation resolutions preserve both histories and subsystem additions.
ARCHITECTURE retains approved Astra I-35 and Main's newer I-36 dynamic-map wording;
manual process text retains both terminal sealing and the new loader behavior.
Generated Vault views will be rendered. No uncommitted Main work or uncleared
TC-1b is imported. Main's shared checkout/ref is unchanged. The build uses index
versions of the two protected kernel test files, restoring exact draft bytes in
finally. Resource use follows the operator's September 25 authorization; Yip
records the Pi lease and a note to Main, without altering Main's old Mac lease.

Evidence goes in work/hi1-main-evidence/. Default image, host suite, native
observer/readiness and relevant graphical regressions need verification on the
merged source. Full SMP verification must precede claiming this integration
qualified. Clipboard remains disabled throughout.

HI1-R14 (open, host harness portability): the full test-rust.sh run on Linux
reports curl's expected native libthyla_rs/std panic_impl collision as FAIL;
the existing NO-HOST classifier only recognizes the Darwin ELF-assembly error
or a failure compiling libthyla-rs itself. Preserve the Linux output, do not
label those tests as passed. Run the canonical Mac host gate for this merge;
keep the Linux classification correction as a tracked follow-up.

Reconciliation results so far: the default full image builds; tools/test.sh
passes with 1727/1727 registered tests and the lean production compile check.
PTY interaction assertions remain called from existing registered tests, so they
do not add table rows to Main's count. The canonical Mac Rust gate passes 2073
tests in 29 crates; 97 are bin-only, four un-host-testable, one test remains
quarantined and libutopia still has 69 stranded tests (not new coverage). The
compiled kernel/libt/Rust 200-byte PTY ABI oracle passes using explicit ELF C
compilation on macOS. The initial default-cc Mach-O attempt failed its ELF
section attribute before producing fixtures and is retained, not counted.
The full five-row SMP matrix is running in exec session 43055, through
work/hi1-main-evidence/run.py; its finally restores the protected test drafts.
Do not edit build inputs, rebuild images, duplicate the matrix or commit until
its actual exit and all rows are checked. Linux host run session 21645 still
holds Pi until it finishes; its unsupported-runtime failures remain separate.
Mac host session 29147 and initial boot session 44239 completed exit zero.

HI1-R15 (investigate): the Linux manual heap/time bounds tests have not completed
after five minutes while the same tests passed on Mac. The process is consuming
one CPU; do not call this a timing flake or PASS. Capture its own thread stacks
and logs before deciding whether it is slow work or a stuck allocator fixture.
No guest manual defect has been established.

HI1-R15 update: two native host stack snapshots show forward progress, first
inside small allocation and later scanning a one-MiB emphasis paragraph. The
time-bound test is waiting on the fixture's deliberate SERIAL mutex. This is
not evidence of a stuck allocator; allow the bounded work to finish and retain
the actual timing/result. Stacks are in manual-linux-stacks*.log.

The background heartbeat finish-halcyon-main-reconciliation is ACTIVE and handles
this exact pending merge after the matrix, including native and graphical checks,
Vault and normal hooks. The Linux host job has a separate process-exit cleanup
watcher (exec session 16303, release-pi-when-host-exits.py) that releases Pi only
after its known SSH process exits and a complete summary is present. Wait for
work/hi1-main-evidence/pi-release.log before acquiring Pi for another job; the
watcher must not release a later lease. It times out after 30 minutes with an
error rather than claiming the old job ended. The heap-bound test has now passed;
the serialized time-bound test and later crates still await the final report.

Current matrix: the first ten default-smp1 boots pass with zero failure categories.
Other rows remain in progress. The merge is deliberately uncommitted until its
fresh verification completes. pending-merge.json pins the final staged snapshot
for this handoff; later status/Vault updates are intentional after verification,
not permission to overwrite unexpected source/index changes. Every normal hook
must use the index versions of the protected test files, restore saved draft
bytes in finally, and co-stage each changed source's owning Vault dossier.


September 25 17:15 UTC pickup update: the Linux host gate exited 1 with 27
passing crates / 1989 tests and five failing crates. curl, ptyhold and tls have
the same native libthyla_rs duplicate panic_impl classification gap (HI1-R14).
manual passed 71/72, including both heap/time bounds; its sole failure is the
missing docs/manual fixture in Astra's copied remote source tree. HI1-R15 is
resolved as slow forward progress: the suite completed in 787.69 seconds. Copy
the matching staged manual fixtures and rerun only that failed catalogue test.

HI1-R16 (open, host allocator fixture): thyla-heap received SIGKILL. Linux's
kernel journal confirms the OOM killer selected its test process (PID 78031,
3580288 KiB anonymous RSS), not a guest assertion or a test timeout. Evidence:
work/hi1-main-evidence/linux-heap-oom.log. The fixture allocates a one-GiB
aligned, zeroed arena per Mock and leaks each Mock/arena for the process lifetime;
parallel tests can accumulate these arenas. Do not rerun this unbounded suite
on Pi unchanged. A bounded fixture cleanup or isolated per-test execution needs
verification; no Linux allocator PASS is claimed. The canonical Mac gate did
pass all 12 allocator tests. This is host test coverage, not bare-metal evidence.

The Pi host run and its cleanup watcher both exited; watcher session 16303
returned zero and pi-release.log confirms release. No Astra lease remains.
The SMP matrix session 43055 is still active: all three default rows now pass
10/10 each with zero failure categories; UBSan rows are in progress. Its source
and image artifacts remain untouched. Native/graphical regressions, final Vault
render/lint and the normal-hook merge commit remain owed. The pending snapshot
was verified before this status-only update and re-pinned afterwards.


### Main reconciliation final verification (September 25)

The original matrix runner 43055 exited zero. All 50 boots passed: default
SMP1/4/8 and UBSan SMP4/8, ten per row, with zero corruption, external-kill,
inject-miss, timing or other failures in every row. smp-verified.json records
its log hash and the restored protected-file hashes. The merged default build
and 1727/1727 boot/unit gate, canonical Mac 2073-test host gate and compiled
200-byte PTY ABI oracle also passed. This is fresh merged-tree evidence.

Fresh paired CI console and graphical images were built from the merged source.
These targeted images omit GOROOT; the preceding full default/matrix builds used
the default payload. Native pty-observer and readiness each pass in 33 seconds.
The graphical session-media scenario passes (68 seconds reported by the runner):
inline View, PNG/JPEG Gallery, zoom/return, SAK takeover and restoration, manual
catalogue/history and live theme change. This scenario uses the legacy Delete
SAK chord and the no-pending-request scene; it is not a new F10 or authorization
proof. Cleared TC-1a Lantern legs 1--5 pass (53 seconds): rich slides, SPACE clear
and repaint, a clean top-aligned view despite prior history, and 200% scale.

Captures and UART logs are retained in work/hi1-main-evidence/graphics/ and its
parent; console-pair/ and graphics-pair/ retain matching kernel/ramfs/pool/key
artifacts and SHA256 manifests. The actual Lex curiata, manual catalogue and
Lantern slide-two captures were visually inspected: readable content, no stale
slide underneath, and clean trusted-scene placement at the tested 1280x800 mode.
No all-modes visual or bare-metal qualification is inferred from these captures.

Linux follow-up: the missing docs/manual fixture was copied from the exact
staged source; the sole failed catalogue/render test now passes. The other 71
manual tests had passed, including both bounds tests. All 12 unchanged allocator
tests pass in separate processes (heap-isolated.log), bounding the deliberately
leaked arena to each test lifetime. This establishes assertion coverage without
rerunning the OOM-inducing all-in-one process. HI1-R16 remains a host-fixture
cleanup task; HI1-R14 remains the Linux native-runtime classifier correction.
The original full Linux gate remains failed, not relabelled green. No guest
allocator defect was demonstrated. The Pi runner exited zero and released Pi
in finally; no delayed cleanup remains.

The HEAD/MERGE_HEAD/index snapshot was verified before documentation updates.
Normal hooks use index versions of the protected test files; finally restores
all four separate drafts exactly. No Main checkout/ref was changed, no TC-1b
was imported, and no independent reviewer or graphical failure-recovery check
is claimed. Remaining interaction implementation is unchanged: the real
controller/host binding and ordered Tapestry focus admission, enforced aggregate
protocol/fid/buffer and kernel-resource limits, expanded service activation,
application clipboard clients, mode widget and transcript/Nora workflows.

## Explicit payload model (October 4)

The focused loom_service_buffers model passes464 states (one member/two leases)
and6416 (two members/three leases), both with two pool generations. Eleven
intentional mutations fail their named safety/temporal properties. Local
retirement needs no peer, CQ delivery/ack or payload return fairness. Single
stream; physical aliasing, real bytes, locks and multi-stream fairness remain
actual-source/runtime requirements. Evidence: work/oct4-async-service/buffer-pools/model-passed.json.
No private activation, new native boot or graphical qualification in this step.

## AS-2e: bounded payload pool core (October 4)

The dormant kernel pool module implements transactional provisional registration,
combined64-member admission, canonical extent exclusion, BUSY/PENDING/LEASED
transitions, full-incarnation/nonce returns and retained results independent of
source refs. No CQ-head hook, peer I/O, allocations, callbacks or private setup
activation. Caller lock, exact backing pins/charges, fixed-I/O exclusion, shared
CQ publication and owner cancellation remain explicit integration obligations.

Actual-source host ASan/UBSan and eleven intended semantic mutations pass. The
shared native fixture runs inside loom.register_buffers; fresh CI image boots
1830/1830. Metadata ledger: bank5128, descriptor32, cell80, copied result48bytes;
these are sizes, not allocation-charge measurements. Relevant broad SMP/UBSan
qualification remains owed for the new core; earlier50/50 was the AS-2a-d base.
No graphical/Pi/runtime-client result is claimed.

First fixture compile failed on POSIX errno names: corrected to canonical T_E_*.
Shared-fixture extraction then produced two wrong member names: compiler caught
both; fixed before execution. First native wrapper treated quaestor's expected
unowned-path return1 as a fatal error, before any build; corrected and adopted
new surfaces into a pool dossier and existing Loom tests into the Loom dossier.
Logs and diagnoses remain in work/oct4-async-service/buffer-pools.

Host evidence: /Users/northkillpd/projects/thylacine-astra/work/oct4-async-service/buffer-pools/core-1791139023201923000
Native evidence: /Users/northkillpd/projects/thylacine-astra/work/oct4-async-service/buffer-pools/native-1791139106929169000

## AS-R8: raw Rust payload ownership corrected (October 4)

Raw register_buffers is unsafe with the full asynchronous alias/lifetime
contract. All ten native call sites now acknowledge and enforce it. Registered
storage exposes checked direct range views. EventRing borrows only a validated
completed slot, Ordered never borrows pending RX for a WRITE completion, and
admission/seat filter tag/phase/length before making any view. Weft getters return
WouldBlock while an operation remains unresolved, including enter/reap failure.
The symlink probe terminates on lost completion rather than reusing its payload.

Actual full Loom module: range runtime checks plus three intended compiler
rejections (unsafe call, alias and premature drop). Tapestry27/27 host tests;
four exact source-mutant failures. Actual Weft getters/wait: controlled enter
and reap failures plus two missing-guard mutants. Fresh native caller build and
CPU1 boot1830/1830 pass. Existing on-wire structs and kernel ABI are unchanged.

Graphical paired-artifact runs: session media71.98s and physical F10 SAK88.98s,
both exit0 with their scenario PASS assertions. Gallery-restored and SAK prompt
1280x800 captures inspected. No new minimum-display or Pi qualification; no
clipboard activation. The old wrapper's removed registration-log assertion
stopped after passing media; source history proves removal in49a574b09, so the
media result was retained and only unrun SAK resumed on hash-verified artifacts.

AS-R8's raw boundary/caller correction is implemented with these focused results.
The owned provided-pool wrapper and broad qualification remain activation gates.
AS-2e's new kernel core likewise still owes its broad SMP/UBSan matrix; earlier
50/50 covers AS-2a-d only. Next: private ring owner, accounting, close/exec/reaper,
then scope/protocol/receipt integration and safe pool clients before clipboard.

Native evidence: /Users/northkillpd/projects/thylacine-astra/work/oct4-async-service/asr8/native-1791139902448434000
Graphics: /Users/northkillpd/projects/thylacine-astra/work/oct4-async-service/asr8/graphics-1791140090219845000

## AS-2f: creator worker accounting through retirement (October 4)

Private worker tickets contain permanent creator stripes, not a retained Proc
pointer. Admission resolves a live, nonterminating creator and its exact pinned
image under the process-table lock, checks the shared thread budget and fills
a previously empty ticket. Refund consumes the same ticket under that lock and
resolves by stripes alone: exec preserves the counter, a reaped creator has no
remaining counter, and a replacement process never receives the refund. Exempt
creators still count workers and cannot overflow the signed counter.

Actual-source host checks under ASan/UBSan pass, including100 two-thread
admission/release schedules and eight intended mutation failures. Native
proc.stripes_smoke extends its real table fixture with cap/refund/image-identity
and actual descriptor destruction; fresh CPU1 boot1830/1830 passes. The image
change is a controlled fixture, not private-ring exec qualification. Its final
version unlinks synthetic Procs before mutating image/count fields.

This internal helper is for the pending private owner; legacy Loom behavior and
public feature masks are unchanged. Private close/exec/reaper, metadata charging,
protocol/receipt integration and safe owned clients remain. Broad matrix debt
now covers AS-2e, AS-R8 and this helper; earlier50/50 covers AS-2a-d only.
Evidence: work/oct4-async-service/owner/{ticket-host-final,native-passed.json}.

## AS-2g: preallocated protocol storage (October 4)

p9_client_init_preallocated accepts the owning scope's charged RX/TX storage
without hidden bulk-TX allocation. It rejects null/short storage before client
publication. The explicit out_buf_owned flag makes destroy free only the legacy
heap-owned bulk buffer; external storage survives abort/destroy and remains the
owner's responsibility. Reinitialization resets ownership. The original init
retains its inline/default and heap-or-inline bulk behavior.

The shared native/host private-client fixture now uses provided buffers for
real framing/request progress and checks bulk boundaries, ownership and reinit.
Actual-source ASan/UBSan passes with13 intended mutants (five storage, eight
progress); allocator instrumentation catches foreign free and leaked storage.
The original wrong-owner mutant triggered ASan bad-free during fixture cleanup
before the assertion could print; a bounded host allocation tracker now reports
that same violation directly. Existing9p_client model197states and five intended
aggregate Invariants counterexamples pass; native CPU1 boot1830/1830 passes.

This supplies storage ownership, not its charge transaction: the private ring
owner must reserve and retain the enclosing allocations. Caller storage must be
disjoint and exclusive until destroy completes. No private ABI or clipboard
activation; full owner/retirement integration and combined broad matrix remain.
Evidence: work/oct4-async-service/owner-storage/{host-final,checked.json}.

## AS-2h: paired payload receipts and foundation qualification (October 4)

The combined foundation at26c21df87 passed50/50 clean boots across default
CPU1/4/8 and UBSan CPU4/8, ten each. Every failure category, including timing,
was zero. Source/index and four protected drafts matched; the runner released
Mac. This covers AS-2e pool core, AS-R8 Rust borrow correction, AS-2f worker
tickets and AS-2g preallocated protocol storage. It supersedes their earlier
broad-gate debt, not the incomplete private runtime. Evidence:
work/oct4-async-service/pool-foundation-matrix/verified.json.

New internal receipt geometry preserves legacy layouts and adds32bytes per CQ
slot only to the optional constructor. Maximum geometry is675840 page-rounded
bytes; allocator occupancy and charge belong to the private owner. Paired
publication uses private geometry/tail, copies CQE and receipt, makes the member
LEASED, then release-publishes the tail. Full CQ leaves PENDING intact. Ordinary
CQEs clear old receipts; the untyped producer cannot mint SERVICE_BUFFER. CQ
acknowledgement and terminal delivery never return a payload.

Actual-source host ASan/UBSan and eight intended assertion failures pass. The
release-store observer checks paired state at publication; it is not an ARM
weak-memory proof. The shared native fixture checks minimum/maximum geometry,
full CQ, corrupt mirrors, explicit return, clearing and counter wrap. Fresh CI
build and CPU1 boot1830/1830 pass. Pool model clean cases464/6416states and all
11 named counterexamples pass. Evidence:
work/oct4-async-service/owner-integration/receipt-host-passed.json and
receipt-native-passed.json. The earlier matrix predates this receipt change;
combined broad qualification of the new private owner remains an activation gate.

These internal helpers do not establish caller identity, pool-to-ring binding,
charges or MORE-before-terminal scheduling. Their caller must retain the ring
and pool, serialize all pool mutations with the same ring lock and enforce
request order. Close/exec/reaper, private slot/protocol integration and safe
owned clients remain. Public feature masks stay disabled; no clipboard, Pi or
fresh graphical qualification is claimed.

## AS-R9: Burrow settlement races the final reference (open)

Review of private retirement found the existing claim/drop/restore sequence in
legacy Loom and full eager VMA detach. After a non-final drop returns false,
another holder may perform the final drop before restore touches the descriptor.
The Burrow lock protects each operation individually, not the interval. Private
retirement must not adopt this pattern. Reproduce the precise interleaving, then
make charge settlement atomic with the drop decision for both refs and mappings.
No runtime failure is claimed yet; source-level lifetime defect under investigation.
Owner edits are uncommitted and private setup is disabled; no gate is active.

## Operator pause: kernel lifetime work (October 5)

At the operator's request, leave the just-reviewed kernel lifetime/refund work
parked and continue independent UI work. AS-R9 remains open, source-level only;
no reproducer, repair or runtime qualification is claimed. Do not resume it or
the dependent private-owner activation without a later operator direction.
The unfinished owner changes are preserved byte-for-byte in
work/oct4-async-service/owner-integration/paused-owner, with base files, patch
and pin.json. They are not applied to source. HEAD remains c822021a2. Four
authority/settings drafts are untouched; no resource lease or job is active.
Continue the approved modal visuals/status work without enabling private async
services or the clipboard endpoint.

## Modal status chip pickup (October 5)

With kernel lifetime/refund work explicitly parked, the independent mode chip
is prepared but unverified. Both status profiles have opaque Nora-role fills,
contrasting three-letter labels and a fixed label width. Existing focused
transcript state selects NOR/VIS; unknown application state selects APP. No
application-report, proportional-caret or clipboard completion is claimed.
Long legacy notices and Instrument host names give the chip room. Mode changes
are in the repaint and test-diagnostic keys; content-dependent chip position
is excluded from the stable geometry key to avoid repeated diagnostic rows.

Tests are written for fallback semantics, theme roles, five-mode rendered
differences, stable slots, both profiles at 100/200 percent and 800/1280 widths,
and long context. None has run yet. Mac requests returned WAITING behind Aux;
Pi tunnel and LAN lookups failed and the Pi lease was released. No Astra job
or resource lease is active. All seven previous automations remain paused.
Exact pickup and source manifest: work/oct5-modal-ui/. Do not claim native
visual qualification or screenshots until this source has actually run.

October 5 verification update: all558 Halcyon host library tests pass, including
the four modeview tests. Evidence: work/oct5-modal-ui/host-passed.json. Mac was
released after9seconds; Main acquired it next. Native build and graphical
mode/focus capture remain pending. Do not repeat host tests without code changes.

## Modal status chip checkpoint (October 5)

The focused transcript now displays an accent-filled NOR/VIS chip in the
bottom status bar; unknown application state is APP. Both legacy and Instrument
painters reserve a fixed-width field and keep long context from displacing it.
Nora-compatible theme roles and text labels distinguish modes. INS/CMD painting
is prepared, but application mode reporting is not connected. This checkpoint
does not implement the proportional block caret or activate clipboard work.

Verification:558 host library tests (four modeview tests), native CI build and
CPU1 boot1830/1830. The isolated mode/focus scenario passed in49.22seconds and
Lantern in93.78seconds, with matched kernel/ramfs/pool artifacts. APP -> NOR ->
VIS -> NOR -> APP and switching from NOR to a new APP tile and back all pass.
Real1280x800 screenshots were inspected: labels fit, chip size stays fixed,
NOR/VIS follow the focused tile. Host tests cover800/1280 widths and100/200scale
for both profiles; no new native minimum-display or Pi qualification is claimed.
Evidence: work/oct5-modal-ui/{host,native,graphics}-passed.json and the
graphics-1791190348111285000 directory. No kernel/SMP/sanitizer matrix was
repeated for these userspace presentation changes. Single-agent self-review is
in HALCYON-MODE-CHIP-SELF-REVIEW.md. Kernel lifetime/refund work stays parked
under the explicit October5 operator direction; the preserved owner draft is
unchanged. Four authority/settings drafts retain their original hashes.
