---
id: sub-corvus
type: sub
title: "corvus — the key agent and connection-owned authentication records"
parent: moc-userspace
code:
  - usr/corvus/src/main.rs
  - usr/corvus/src/provincia.rs
  - usr/corvus/src/recover.rs
  - usr/corvus/src/sessions.rs
  - usr/corvus/src/store.rs
  - usr/corvus/src/founding.rs
  - usr/corvus/src/limit.rs
  - usr/corvus/src/secret.rs
  - usr/corvus/src/lib.rs
  - tools/test-corvus-sessions.py
  - usr/corvus/Cargo.toml
audit: hard
guarded-by: [inv-i22, inv-i23]
validated-by: [spec-corvus, prose, gate-smp]
locks: []
hazards: []
abis: []
design: ["docs/CORVUS-DESIGN.md", "docs/IDENTITY-DESIGN.md", "docs/USER-AUTHORITY-DESIGN.md", "docs/FIRST-START.md"]
created: 2026-08-04
updated: 2026-12-30
---

## Administrative authority specification

`docs/USER-AUTHORITY-DESIGN.md` is approved for implementation,
tracked by [[arc-user-authority]]. It does not describe implemented Admin scopes,
mandates or transaction verbs. Existing code remains the as-built contract.
The operator approved the detailed contract after reviewing `44d158c3`.
Runtime implementation and exact numeric ABI reservations are still pending.

## Graphical Lex curiata

Corvus uses the kernel's current episode to select its serial or graphical
transport: QUERY's `code` states the medium, and the seat's phase plays no part
([[dec-2026-11-02-seat-episode-medium]]). When the kernel says no episode is open,
one ended between the `sak` note and the query: Corvus reports it, prompts nowhere
and sends no END, since an END could close a newer episode. The graphical transport sends bounded semantic identity/capability/term
frames to [[sub-lictor]], waits for their actual visibility acknowledgement, then
reads key bytes only from the generation-bound kernel queue. Mask counts are
separate from authorization content. Key verification, wrong-key counters,
eligibility, requester-incarnation revalidation and request expiry remain Corvus
policy. A graphical grant is held until physical restoration; Corvus ends the
episode and waits for that commit before releasing the deferred success reply.
It sends END only while QUERY still names its own graphical episode, and reads a
commit as normal at the generation it holds: a failure's return to normal moves
the generation, and the reply is then an internal error
([[dec-2026-11-02-seat-failure-retires-generation]]).
The terminal tool receives status and capabilities, never the authorization key.

## Purpose

The key agent. corvus is where a user's cryptographic identity lives: a
hybrid X25519 + ML-KEM-768 keypair, wrapped at rest under a
passphrase-derived key, unwrapped into locked RAM for the duration of one
authenticated session, and used from there to open the data-encryption-key
envelopes that make a per-user encrypted home readable.

Four authorities converge in this one daemon, which is why it is the
tree's smallest program with the largest blast radius:

- **Authentication.** It is the only thing that can turn a passphrase into
  a live identity. `login` does not verify passwords; it asks corvus to.
- **Key custody.** The unwrapped keypair exists in exactly one place in
  the system — corvus's `mlockall`ed, undumpable, untraceable address
  space — and leaves it only as a derived DEK for a dataset its owner
  requested.
- **Elevation.** The clearance database (who may activate which level,
  and what capability set that level confers) is corvus's, and the
  activation path is what mints a legate.
- **Recovery.** The second keyslot — a BIP-39 phrase that unwraps the same
  keypair — is minted, stored and rolled here, for users and for the
  system identity alike.

It is *not* the identity name service alone: `RESOLVE_ID` / `RESOLVE_NAME`
exist, but the interesting half is that everything above rides the same
**15-verb** wire on the same one connection.

## Contract

**Imperium authorization (2026-09-17).** Verbs 19 (IMPERIUM_REQUEST) and
20 (CLEARANCE_LIST_SELF) add the lex curiata flow. The request records intent;
only a SAK-backed trusted episode renders the exact restricted cap set and
accepts the imperium key. `provincia.rs` composes that trusted panel. The
imperium level includes DAC_OVERRIDE, CHOWN, KILL, POST_SERVICE and POWER; the tool
can restrict it, never expand it. The panel begins a new row for a name that would reach its frame:
the serial grid is 64 columns wide, and until 2026-12-25 it cut what came after, so a fifth cap would have
been conferred unseen (`provincia::tests`, over every set of names). No level may hold a cap that the
graphical frame refuses; the build checks that against `lictor::model::CAPS`. The pending peer is revalidated before
conferral, and the propagating grant is redeemed through the kernel. Key
state, eligibility and rate limits remain corvus-owned. See [[sub-imperium]]
and `docs/IMPERIUM-DESIGN.md §11` for the integrated contract. The request's
60-s window runs from the request to the SAK; a SAK past it answers TIMEOUT
without a prompt, and the key prompt then has its own 60 s from the SAK, so a
requester cannot time a verdict into the person's typing. The key may hold letters
outside ASCII, since a keyboard layout may type them: Backspace takes the whole last
letter, and the panel shows one mark a letter (`libthyla_rs::utf8`,
[[sub-libthyla-rs]]); the bound (`MAX_PASS_LEN`) counts bytes. Every trusted panel
closes only on Enter or Esc, or its bound, and swallows every other byte
(`console_wait_dismiss`), so the rest of a key typed into a panel never reaches
the surface the episode returns to ([[dec-2026-11-05-panels-enter-or-esc]]). A
verdict waits on both media, and waits even when its frame was not confirmed
visible; on serial it says `press Enter` under the outcome (`compose_verdict_panel`;
`im3-lex-curiata` arm 1 types a letter at it). Until vote 70's audit a serial verdict
did not wait at all. Each console line about a request (made, timed out, refused,
conferred) is one write, so no other program's line can land inside it:
`ls-graphical-sak-client-death` and `ls-graphical-sak-no-compositor` read the
first of them whole.


Graphical service ownership was approved on 2026-09-18; see
[[dec-2026-09-18-graphical-sak-portability]]. The visual specification is
`docs/HALCYON-TRUSTED-EPISODE.md`; ownership and backend obligations are in
`docs/GRAPHICAL-SAK-OWNERSHIP.md` and `docs/GRAPHICAL-SAK-PORTABILITY.md`.
The service is a TCB member. Corvus must not accept secrets before exclusive
presentation/input acknowledgement, or bypass existing request/grant validation.
Pi 400/Pi 500 require independent hardware qualification. Graphical episodes are implemented and runtime-tested; serial is an explicit
recovery setting. Halcyon and Beacon
must never collect the Imperium key through an ordinary surface.

**Reached as a 9P server.** corvus posts `/srv/corvus` and serves a
two-node namespace: a directory root containing a single `ctl` file.
Verb frames travel as `Twrite` payloads on `ctl`; responses drain back as
`Tread` payloads. The verb layer is deliberately *inside* 9P rather than
beside it — a client needs no new syscall, only walk/open/write/read.

**A request frame** is a 4-byte header — verb id, protocol version,
16-bit payload length — followed by the payload. A version mismatch or an
over-length payload is answered `BadFormat` and then the connection is
torn down, because the wire contract says a stream cannot be safely
re-synced across a framing disagreement. The reply is delivered *before*
the EOF: the teardown is deferred until the staged response has been fully
drained by a subsequent read.

`ctl` is **message-oriented, not a byte stream.** A `Tread` ignores the
offset the client presents and drains instead from corvus's own
per-connection cursor into the staged response, resetting the cursor when
the response is exhausted so the next read returns zero bytes. The 9P
offset would be racy on a verb-by-verb pattern — two reads of one reply
could disagree on where they are — so the server owns the drain position
and random-access reads on `ctl` are meaningless. The only client is the
kernel-internal 9P client the transport drives, which reads each reply
whole.

**A response frame** is three bytes — status, 16-bit payload length —
plus payload. Ten statuses: OK, BadAuth, PermissionDenied, NotFound,
RateLimited, BadFormat, InternalError, Timeout and Busy (a deferred reply's
outcomes), and Unfounded. The distinction between BadAuth and
NotFound is deliberately *not* preserved at the AUTH boundary — an unknown
user and a wrong passphrase both return BadAuth, so the wire does not
enumerate accounts.

**The verb space is 1..21 with eighteen built.** Verbs 2
(`CHANGE_PASSPHRASE`), 6 (`USER_DELETE`) and 9 (`ROTATE_KEY`) are rows in
`CORVUS-DESIGN.md` §6.4's table — with byte-level payload formats, in the
same table and the same style as the eighteen that exist — and no handler.
Neither the table nor the source marks them, and the ten statuses have no
way to say "unbuilt": a spec-conformant `CHANGE_PASSPHRASE` lands on the
dispatcher's default arm and gets **`BadFormat`**, which means *your framing
is wrong* when the framing was right. The absence of verb 2 in particular is
a user-visible consequence and not just a gap in a table — see the caveats.

**A system without an owner is served one verb.** The mark `unfounded` in the store,
looked for once at the start, says that nobody owns this system yet. Then corvus loads no
identity, no user and no clearance, whatever lies there, and every verb but `FOUND` (21)
answers `Unfounded` (9): above all `USER_CREATE`, whose bootstrap would let the first caller
make itself the first user. `FOUND` has two steps on one connection. *Begin* takes a name
and a passphrase, and a key for `imperium` or none (vote M147), makes the user's and the
system's key pairs, keeps their four wraps and the key's verifier in memory for that connection alone and answers with the one phrase of both; it writes
nothing. *Commit* removes whatever has the names of the four files, readable or not, since
nothing there was ever loaded, and voids what the disk still owes of them (`Owed::void`); then it writes the user's wraps and `identity.db`, then
the eligibility for `imperium` with its verifier if there is a key (`found_admin`, whose failure fails the commit), then the
system's two wraps, then renames the mark to `founded`, each step synced before the next. That last step
is the founding: a cut before it leaves a system that asks again. `store::turn` gives the mark
its name back when the disk refuses to save that: the
server would save the change with the next sync of anybody, and joey, which looks for the
mark, would offer a login that corvus refuses to everybody. Where `founded` lies there must be an
`identity.db`, or corvus does not start: the empty table of a lost one would take the next caller for
the first user. The caller has to
be of the system's principal and hold `CAP_SET_IDENTITY`, read of the living peer at each
step (`founding::may`). On a system with an owner `FOUND` is refused whoever asks. A store with neither the
mark nor an identity is a damaged one, and corvus still refuses to start on it
([[dec-2026-12-24-first-start]], [[sub-founding]]).

**A new name has at most 24 bytes** (`MAX_NEW_USER_LEN`), for `FOUND` and `USER_CREATE` alike. The
user's services have it in theirs, and the kernel takes 32 bytes for a service: with 28 nobody of that
name could log in. A table and every other verb still take 32.

**A session** is one user, one 33-byte opaque token, and one unwrapped
keypair. `AUTH` mints it and returns the token; `WRAP` / `UNWRAP` present
the token; `SESSION_CLOSE` or the owning connection's close ends it and
wipes the keypair.

**Its filesystem world is a capability.** corvus is handed a storage-root
descriptor at fd 0 and `chroot`s to it before doing anything else that
touches a file, so every path it later names resolves inside that
capability and nothing above it is reachable. A missing or invalid fd 0 is
a fatal boot error, not a fallback — see [[inv-i23]].

## Mechanism

**The startup order is load-bearing and reads backwards.** corvus posts
its service *first*, using the namespace it inherited, and chroots
*second*. That is not an oversight: the chroot displaces the namespace
root, after which `/srv` is unreachable, so the post must precede it. The
listener survives because it is a capability — a handle, not a name. This
is the one intentional use of the inherited namespace, and the comment
that says so is the reason the ordering has not been "tidied" into
breaking the daemon.

Everything after that is fail-closed and boot-fatal, in a fixed order:
lock memory, disable core dumps, disable tracing, prove the CSPRNG
answers, prove the storage capability confines (create and read inside it,
and assert a path above it is *unreachable*), self-test the recovery codec
and wrap layout, load the host-baked system identity, load the identity
database, load the clearance database. Any failure exits rather than
serving. The confinement smoke and the recovery self-test are the
interesting two: neither proves corvus works, both prove a specific
silent-brick cannot have happened.

**The 9P server is the template's ancestor.** The per-connection state
machine — Tversion, Tattach binds the root fid, Twalk to `ctl`, Tlopen,
then Tread/Twrite — is the same shape [[sub-ptyfs]], [[sub-tapestryd]] and
[[sub-netd-server]] use, because the shared 9P codec those three link was
lifted out of corvus's private module. corvus is the original; the other
three are descendants. That inverts the usual reading of a shared
template: a fix that reached the library reached them, and a fix that
reached only a descendant did not come back here.

**Verb frames accumulate across writes.** A `Twrite` payload is appended
to a per-connection accumulator, which is then scanned for one complete
frame. The accumulator is capped at twice the maximum frame, and an
overflow *clears* it rather than latching — so a pathological client that
never completes a header gets an error and can then recover, instead of
wedging the connection permanently.

**Exactly one frame is dispatched per write.** A client that pipelines a
second request before draining the first response is a protocol error, and
the staged response is simply overwritten. Strict request-response is the
contract; corvus does not multiplex.

**Authorization is re-queried, never remembered.** Every capability-gated
verb — USER_CREATE, GROUP_CREATE, ADMIN_ELEVATE, RECOVER of the system
subject, and the three clearance-administration verbs — asks the kernel
for the peer's *current* capabilities and console attachment at the moment
of the call. The peer snapshot taken at accept time is deliberately not an
input to any gate, because capabilities are mutable on a live process (a
peer can elevate mid-conversation) and console attachment is revocable in
both directions. A dead peer or a failed query yields zero capabilities,
so the gate fails closed by construction rather than by a branch.

The accept-time snapshot is captured by one `t_srv_peer` read, and **that
read is itself fail-closed**: a non-zero return closes the just-accepted
handle rather than pushing a connection whose identity is unknown. It is
not that the snapshot authorizes anything — it deliberately does not — but
that a *failed* read must never be aliased with the zero-capability value a
live gate treats as fail-closed. Refusing the accept keeps "no identity"
and "no capabilities" distinct, which is the property a future
administrative verb reading the snapshot's caps or stripes would depend on.

**Persistence is atomic-by-rename, and it is over when the disk says so.** The identity
database, the clearance database, the wraps and keyslots that RECOVER rolls and the storage
probe all go through one routine, `replace_file`: the content is written to a temporary name and
fsynced, the content that the file has now is written beside it as `<file>.old` and fsynced, the
new one is renamed over the real name, and the directory is fsynced. That last answer counts. When
it fails, the new content has the name and perhaps not the disk; the old one is renamed back, the
caller rolls its tables back, and the verb answers an error. Otherwise a person would throw an old
recovery phrase away for one that a power cut takes back. **The old content is on the disk before
the change is made, because afterwards it may be too late to put it there**: Stratum's commit fails
without ending the pool when somebody's buffered data find no room, and the next commit that passes
saves the refused change too, whoever makes it. A rename needs no commit and less room than a write,
a server that refuses one has changed nothing, and once it is done every commit saves the old content.
**`<file>.old` is only ever renamed**: until the name is back it is the one whole copy, so when its
rename is refused the old content is written from memory to the temporary name and renamed from there
(`store::settle`). What is left is a fsync that has to go well (`store::Owed`): no further change of
that file is taken before, `RECOVER` refuses while the recovery wrap is owed, and the server loop tries
again after ten times as long as the last try took, from a second to a minute, for a try is a commit of
the whole pool in the loop that serves everybody. No verb tries out of turn: anybody can send `RECOVER`
with a junk phrase. A power cut before that leaves the one content or the other, whole; what it leaves
beside the file goes when the next start has read the file (`store::forget`), and that removal is synced
too, for an old wrap opens with an old passphrase. When a change is saved and its `<file>.old` cannot be
removed, or the disk does not take the removal, corvus says so and tries again on the same clock
(`Owed::left`, `store::clear`); the change stands, and no other waits for that. What a power cut left beside
a file is removed at the start that reads it, with the same words and the same second try (`Owed::leftover`). A file that
cannot be read is left alone, and so is the change, unless the caller has its content in memory (the
two system wraps) or says that it may go (the wrap that RECOVER replaces because it cannot be read).
The steps, the list and its clock are `corvus::store`, over two traits, and its host tests let every
step fail, up to three in one run, let others commit between them, and refuse more than one try to settle. The first wrap and keyslot of a
user are created, not swapped, and past the list: a debt is a user's, and no verb takes a user away. What
lies at their names already is set aside first, both files under one number (`store::set_aside`,
`hybrid.corvus.1`), and never removed: a creation that broke off leaves keys that open nothing, but
beside an `identity.db` from before they are the only ones to a home. Only a founding removes them, on a
system where no key opens anything yet. A present-but-corrupt
database aborts the boot rather than silently re-bootstrapping — which
matters because the first user creation is the one that needs no
authority, so a database that reads as empty would hand the next caller a
free hostowner candidate. A database that cannot be opened is no empty one either:
`store::opened` takes only the kernel's ENOENT for absence, and any other failure
refuses the start, for both databases and for the mark of a system without an owner.

**The on-disk split is a secret boundary.** Two kinds of artifact persist: a
central identity database, and per user a keypair wrap. The identity
database is **non-secret** — a uid-to-name-to-group map, the shape
`/etc/passwd` is world-readable in — and it is serialized as exactly that,
never carrying a salt, nonce, ciphertext or tag. The keypair wrap is the
only secret written, and it is ciphertext, openable solely with the
passphrase- or phrase-derived key, so no plaintext secret ever reaches the
filesystem. The two commit in a fixed order: the wrap is made durable
*before* the identity record that names it, so a crash between leaves a
harmless orphan wrap rather than a record pointing at a missing secret. The
mirror holds at load — a user whose wrap is missing or corrupt is dropped
fail-closed, logged and not authoritative for login, rather than admitted
without a usable secret. Such a user leaves the live table for `UNREAD_USERS`, not
the database: `identity_db_serialize` writes both, and `USER_CREATE` counts both for
the first user, the name and the bound. Before that the next save removed the record,
and a creation of the same name put a new key over the one that opens the home. The start names
each unread user and counts them beside the others (`identity.db loaded (2 users, 1 unread)`).
`RECOVER` alone looks among them: the phrase opens the other wrap of the same keypair, so once
the lost one is written anew, `unread_user_is_back` moves the record to the live table and
registers the user's dataset. Without that, one damaged file shut a person out for good who held
the key to it, and a start on which no wrap could be read left nobody who could log in.

**Clearance activation has three forms, and the newer two quote nothing.**
`CLEARANCE_ACTIVATE` (verb 15) is the **bearer** form: present a session
token, and the grant lands on whoever presented it. `CLEARANCE_ACTIVATE_SELF`
(verb 18) is the same verb with the token removed — the identity comes from
the connection's kernel-stamped principal, so the caller is authorized as who
it demonstrably *is* rather than what it can quote. That is the Plan 9
factotum shape, and it is strictly tighter on two axes: there is no bearer
secret to steal or delegate, and the identity axis and the grant target
become the same Proc, where verb 15 lets them differ.
`CLEARANCE_ACTIVATE_CHILD` (verb 22) is verb 18 with another target: a living direct child of the caller,
named by its pid, that was born without a root and cannot reach corvus. Every gate is about the caller; then
`child::target` decides whom the grant is made out to: only for a level marked `to_child` (`jit` alone), only a
child the kernel vouches for on this connection (`SYS_SRV_PEER_CHILD`), only one that runs as the user the
clearance was decided for. A second registration for the same stripes replaces the first, which is why any other
process has to be out of reach. An assertion over `CLEARANCE_LEVELS` stops the build when a level other than the
JIT is marked. A child that ends between the kernel's answer and the grant is `NotFound` like one that was never
there (`child::not_granted`): the kernel takes no grant for it. Host tests in `child.rs`; `/bin/jit-prover child` is the proof on the device
(ls-ci).

Both survive because both are needed. The boot provers run as the system
principal — joey spawns them with a plain spawn, no identity stamp — so they
are not corvus users and must AUTH to borrow a user's identity. Switching
verb 15 in place would have broken all three, so verb 18 is additive and 15
is byte-unchanged. The fork is the identity and nothing else: both share one
grant helper for eligibility, the re-auth requirement, the self-restrict mask
and the kernel grant. Verb 18 satisfies re-auth without a token by requiring
a live session for the **same principal, compared by id rather than name** —
corvus knows the user authenticated, the kernel vouches this Proc is that
user, and with nobody logged in it fails closed.

It was also a **distinct verb rather than a magic value inside 15**, on the
stated reasoning that two authorization paths should be nameable on the wire
and separately auditable, not discriminated by payload length.

**One clearance level is a user default, and the argument is containment
rather than harmlessness.** Every minted user is seeded eligible for `jit`,
and users minted before the seed existed are healed at load, so an existing
pool repairs itself with no migration step. The authority argument: `CAP_JIT`
emits code only into the **caller's own** process under the I-42 dual map —
the code Burrow type is refused by the cross-Proc share and the construction
handle is dropped at creation, so no handle exists to transfer — and it stays
elevation-only and activation-gated. The eligibility table remains
authoritative for every other level.

The cost is stated at the site rather than elided, which is what makes it
worth recording here: widening eligibility from one user to all users
multiplies the population of *tokens* that yield `CAP_JIT`, and what bounds
that damage is I-42's self-process containment, **not** the eligibility
table. Verb 18 has no such gap. The seed also consumes one eligibility slot
per user, so the admin-grantable remainder is half the table's nominal size.

**Recovery is a second keyslot, not a backdoor.** The recovery wrap holds
the *same* keypair under a phrase-derived key, so recovering does not
re-encrypt any data — every existing DEK envelope stays valid. corvus
stores no copy of a keypair that any authority other than the user's own
passphrase or own phrase can open; the host owner has no user-data
recovery verb at all. That is the no-escrow property, and it is what makes
mutually-encrypted homes survive a malicious host owner.

**A user's recovery takes no token and no capability** — the user has lost
the passphrase and so cannot AUTH, and a user-held recovery that needed the
admin would not be user-held. What bounds the unauthenticated Argon2id it
runs is a per-subject rate limit charged only on a checksum-valid-but-wrong
phrase — a typo fails the cheap BIP-39 checksum first and is never charged —
so a legitimate holder never closes it by themselves, and a guesser gets five
expensive attempts a minute. **System** recovery and its sibling
`ADMIN_ELEVATE` add one gate: live console attachment, because the system
identity is the most privileged secret and must never be reachable from a
non-console peer. Both verify the system passphrase by a *real* Argon2id +
AEGIS unwrap of the host-baked system wrap (minted by [[sub-corvus-mint]]) —
the keypair it yields is wiped at once because only the yes/no is needed —
not the byte-comparison the v1.0 placeholder used before the wrap existed.

**The two wraps commit in a fixed order, and that order is a crash-safety
property.** A recovery re-wraps the keypair under the new passphrase and
rolls a fresh phrase, committing the passphrase wrap *first* and the recovery
wrap second. Because both hold the same keypair, a crash between them strands
nothing: the new passphrase is already live and the old phrase still valid,
so the user can log in and re-run recovery.

**A recovery has two steps, so that a phrase is saved only when somebody has it**
([[dec-2026-12-25-recovery-in-two-steps]]). The first opens the keypair, wraps it anew
and answers with the fresh phrase; nothing is written. The second, `2` on the same
connection, saves both wraps. What was begun (`Recovery`, in the connection) is two new
wraps and the bytes of the one that the phrase opened, and nothing that opens anything.
It goes with the connection, a Tversion, the next begin and the commit, whether that
succeeds or not. The commit asks again for what may have changed since: the console, for the
system identity; a wrap that is still owed; and that the recovery wrap is the one that was
opened. Without the last, two who begin with the same phrase would both succeed, and the
phrase that the first of them wrote down would open nothing. `BadAuth` says only that. A wrap
that cannot be read is `InternalError` at both steps: the subject is known by then, nothing has
changed and the old phrase is still the one that opens, so nobody is to be told that it is wrong.

**The provisioning window is bounded, not an escrow.** Because user creation
is admin-driven, the provisioner sees a user's *initial* recovery phrase
once, in the creation reply — the same trust window as an admin-set initial
passphrase. corvus keeps only the ciphertext wrap, never the plaintext
phrase, and the window closes the moment the user runs recovery, which rolls
a fresh phrase shown only to them.

## Data structures

**`Sessions` / `Session`** — eight records, bounded by the existing connection
limit. Each immutable record contains the owning Proc stripes, connection id,
principal id, user, token and unwrapped keypair. AUTH refuses a second record
for the same owner or connection and checks token uniqueness. Every token
lookup compares all token bytes in every slot. Only the owning connection's
close or owner-authenticated SESSION_CLOSE clears it; clear volatile-wipes
user, token and keypair. Borrowed tokens select a record but cannot retire it.
Server exit clears the whole table even after a loop error.

**`Conn`** — the per-connection arena: the handle, a monotonic
process-unique identifier assigned at accept, the peer snapshot, the 9P
protocol state (version negotiated, fid table), and four buffers —
incoming 9P bytes, outgoing 9P bytes, the verb-frame accumulator, and the
staged response with its drain offset. Plus one flag: tear down once the
staged response has drained. The two that take in what a client sends are of
the type `Secret`, a buffer of a fixed room that never moves and wipes every
byte it gives up: the consumed front, a cleared content, what a failed read
left behind. The accumulator's room is two frames.

**`CorvusUserState`** — the per-user record: name, principal and group
identifiers, and the wrap parameters (Argon2 costs, salt, nonce,
ciphertext, tag). The ciphertext is the encrypted keypair; the record is
what the identity database serializes.

**The eligibility table** — `(subject kind, subject, level)` triples,
where the subject is a user or a group. A user is eligible for a level if
a triple names them directly or names a group they belong to.

**The table of wrong recovery phrases** (`limit.rs`) — for each subject, when
its last five checksum-valid-but-unwrap-failed attempts were. Five in any
sixty seconds and no sixth; each place comes back sixty seconds after the
attempt that took it, and a right phrase clears its own subject. A refused
attempt is not counted, so a closed subject opens by itself. A typo fails the
cheap BIP-39 checksum first and is *not* counted. The table is static, with one
place per possible user *plus one* for the fixed system subject, so no subject
is ever let through uncounted for want of a place.

## Concurrency

corvus is single-threaded. One `poll` over the listener and every live
connection, then a service pass; no locks, no shared mutable state across
threads, and none of the wait/wake reasoning the kernel notes carry.

**A full table waits.** The listener stays in the poll set at index 0 and is
asked about (`POLLIN`) only while `conns.len() < MAX_CONNS`. At eight
connections it is asked nothing: a connect that waits on the kernel's accept
backlog is then not an event, the poll parks (for good, or until a pending
imperium request's expiry), and the waiting client is bounded by its own
handshake deadline. The listener's
hang-up is reported whether asked or not, so the teardown arm is unchanged.
A connection that closes ends the poll through its own entry; the next pass
has room, asks again, and accepts what waited. This rests on two kernel
properties the suite holds: a listener reports `POLLIN` only when asked
(`svc_listener_poll`), and a wake that finds nothing asked about sleeps again
rather than returning (`poll.devsrv_listener_unasked_parks`,
[[sub-kernel-poll]]). On the device, `/bin/srvfull-probe` in joey's ladder
fills the table, leaves one connect waiting, reads corvus's CPU time across
the wait (a quarter of the window is the bar; a loop that never sleeps takes
all of it, whether it returns to EL0 or turns inside the kernel, since a
running thread is charged at every tick), then frees a slot and requires the
waiting connect to be served ([[sub-stratum-boot]]).

Up to eight connections interleave at request granularity. D7 removes the
single global AUTH slot: independent owners, including the same principal,
may authenticate concurrently. WRAP/UNWRAP and token-bearing clearance calls
select the exact token's record. CLEARANCE_ACTIVATE_SELF checks whether the
kernel-stamped principal has a live authenticated record. No selected-session
global or cross-dispatch borrow is used. The actual module's three host tests
and four deliberate mutants cover owner retirement, collision, reuse and wipe;
real login overlap supplies the userspace integration witness.

The following AUTH-gate history describes the implementation before D7.

### The AUTH gate is a narrowing, not a design — and it cost a capability

This note previously presented the AUTH gate as the load-bearing safety
mechanism. That identified the right mechanism and gave it the wrong
character, which #139 settled by reading the model against the code.

`corvus.tla`'s `AuthSuccess` says `~(\E s \in sessions : s.owner_proc = p)`
— no session owned by **this** Proc. The model permits concurrent sessions
from different Procs. The implementation refuses AUTH from *any* Proc while
*any* session exists, because there is one global slot to overwrite. The gate
is therefore **strictly stricter than the model**, and the comment that
claimed spec authority for it quoted the formula correctly while paraphrasing
away the `s.owner_proc = p` — the exact clause the strictness hides in.

The narrowing was sound for the world it was written in: joey the only
console-attached Proc, one connection per peer. Login and user programs
arrived later and the bound stayed. **A correct bound whose reason had
expired**, and the consequence was structural rather than a visible refusal:
no post-login program could obtain a session token, so token-gated
`CLEARANCE_ACTIVATE` was unreachable for every user-launched program — with
`CAP_JIT` inside it, i.e. all of GL. A whole capability class walled off, in
a system whose eligibility table said the user was allowed it.

The fix routes around the gate rather than widening it (verb 18, below),
because widening re-opens the A-5b cross-session-wipe question that
`owner_conn_id` closed. The multi-session lift remains what the model already
describes.

**The layering is the lesson.** This note's own caveat correctly found that
the single-slot justification cites a kernel cap that no longer exists — and
then rested the safety argument on the AUTH gate, without checking that the
AUTH gate's *own* justification was the same expired cap one layer down. An
expired premise does not sit in one comment. It is inherited by the argument
written to replace it, where it is harder to see because it now appears as a
conclusion.

## Invariants enforced

**[[inv-i23]]** — corvus is the worked example of a service bounded by its
endowed storage capability. It chroots to the handed descriptor before its
first file touch and proves the confinement at boot by asserting that a
path above the capability is unreachable.

**[[inv-i22]]** — no identity carries ambient authority here. corvus
authenticates but does not elevate on its own initiative: every
administrative verb gates on a capability the *peer* holds, re-read live,
and the privileged pair (system recovery, admin elevation) additionally
requires live console attachment. corvus is the mechanism by which a
scope-bounded legate elevation is created, not a holder of standing
authority.

The invariant reaches the numbering as well as the verbs. Identifiers are
minted from one monotonic counter that starts above a low reserved range
and refuses to reach the reserved top — a single `>=` test covers both the
system principal and the null sentinel, because a compile-time assertion
pins their ordering — so an assigned id can never *be* a privileged
principal. The counter is persisted, so a freed id is never re-minted, and
a user's private group takes its gid from the same counter, which is what
keeps `uid == gid` collision-free.

**The unwrap owner gate** — a DEK envelope is opened only when the
session's bound user is the recorded owner of the named dataset. A
cross-user unwrap is refused even with a valid token, which is the
property the design's model names explicitly and carries a negative
counterexample for. The check is a cheap ownership-table lookup and
precedes any crypto: the keypair is not copied out of the session slab
until the caller is authorized, so an unauthorized unwrap costs nothing and
never brings key material onto the code path.

## Error paths

Boot failures exit; there is no degraded mode. A failed hardening step
reports a numbered stage and dies, so a boot log identifies which of the
five steps failed without a debugger.

The same posture holds at runtime for the CSPRNG. corvus proves it seeded
at boot, so a *later* `getrandom` failure inside any verb is an invariant
violation, not a recoverable error: the RNG adapter exits the daemon rather
than return short, so there is no soft path by which a token, salt or nonce
is drawn from a generator that has stopped answering.

At the wire, malformed frames answer `BadFormat`. Two of those are
fail-stop rather than continue — a protocol-version mismatch and an
oversize payload — because after either the byte stream's framing is
unknown. Everything else is a normal reply and the connection continues.

Inside a verb, the discipline is that every early return still scrubs.
The failure paths through AUTH wipe the derived key, the unwrapped keypair
copy, and the token entropy independently, because each is reached before
the others exist. The pattern is uniform enough that its absence would be
conspicuous.

A frame is wiped when it has been dispatched and a reply when it has been
written, not only at the end of the connection: the request is read where it
lies in the incoming buffer and the reply is written from the outgoing one, so
neither has a copy to forget. Connection teardown wipes all four buffers once
more, because a client may leave in the middle of either.

## Performance

Argon2id at 16 MiB and two passes for a login, eight passes for a
recovery — deliberately expensive, and the reason corvus carries a 24 MiB
static heap. The memory cost is the bringup quarter of the design default,
bounded by that heap; the cost parameters are stored per-record on disk,
so raising them later resizes the heap rather than invalidating wraps.

Everything else is negligible: the identity database is tens of kilobytes
at the maximum user count, the 9P messages are one page, and the daemon is
idle in `poll` between logins.

## Prosecution

- **The authority gates re-query.** Any new gated verb must ask the kernel
  for live capabilities rather than reading the accept-time snapshot. The
  snapshot exists to satisfy a model property, not to authorize anything;
  a gate that reads it is stale in both directions.
- **Fail-closed on a failed query.** The live-capability helper returns
  zero on any error and on a dead peer. A caller that distinguishes "query
  failed" from "no capabilities" reintroduces the branch this design
  removed.
- **The chroot precedes every file touch, and the post precedes the
  chroot.** Reordering either breaks a different thing: a file touch
  before the chroot escapes the capability, and a post after it cannot
  find `/srv`.
- **The session is installed and cleared whole.** Adding a setter for the
  bound user or the keypair would make the immutability property checkable
  instead of structural.
- **Wipe on every path.** A new early return inside a verb must scrub
  whatever secrets already exist at that point. The existing paths scrub
  the derived key, the keypair copy, the token, the payload buffer and the
  response buffer at distinct points. On a plain vector `clear()`, `drain()`
  and `truncate()` only shorten it: the bytes stay in its capacity, and a
  later wipe of the vector does not reach them, because it goes by the length.
  A growing vector leaves its old bytes in the heap. What takes a secret in is
  therefore a `Secret`.
- **The accumulator cap must stay reset-on-overflow.** Latching it wedges
  the connection for every subsequent write, which is the bug the current
  form was written to close.
- **The first-user bootstrap is unauthenticated by design.** Any change to
  how "no users exist" is determined is a change to who may become the
  first host owner — which is why a corrupt identity database aborts the
  boot rather than reading as empty, and why a user who cannot be read still
  counts. `ls-corvus-kept` damages the disk between starts and asks for both, and for
  what a start removes beside each file.
- **Only the mark means "no owner".** A founding that could be reached by a missing file
  would turn a damaged system into one that takes the next comer for its owner. The mark
  goes last at a commit, comes back when that was not saved, and nothing is loaded while it is
  there.

## Seams

The **recovery rate limit is in memory**: a restart clears it. The daemon does
not restart in normal operation — its failures are boot-fatal and it is
spawned once — but the persisted limit of C-16, which covers authentication
as well, is a separate design item that has not landed. As long as a program
keeps trying wrong phrases for a name, that name's owner has to win one of the
five places of a minute; authentication would have the same weakness, at every
login.

**Multi-session** is implemented by D7 as described above. The historical
single-slot caveats below explain its origin; they no longer describe AUTH.

**No `Tflush`.** The 9P server has no flush handler, because the
kernel-internal client is single-flight — it blocks for each reply before
issuing the next request, so no request is ever outstanding to cancel. A
pipelined client would need one; this is the transport-layer twin of the
separate transport constraint; multiple AUTH records do not implement Tflush.

**Rate limiting does not cover authentication.** Repeated wrong-passphrase
AUTH attempts are bounded only by the cost of Argon2id itself.

## Caveats

- **Nothing drives a recovery wrap that cannot be read.** `recovery_wrap` answers `InternalError` for it at
  both steps, by reading alone: no test and no scenario has a disk that fails that one read.

- **The session table is the crate's library half (2026-11-04).** `sessions.rs` and the
  three bounds it holds moved behind `src/lib.rs`, so `tools/test-rust.sh` runs its tests,
  which no gate had compiled. The server stays the binary, and its dependencies sit
  behind `backend`. The guest's text is the same size with functions in a different order.

- **The justification for the single global session names a kernel cap
  that no longer exists** (task #148, **still open, re-measured
  2026-08-16**). The session table's comment explains that one slot is
  adequate because a per-process kernel cap of one connection means at most
  one is live. The design is still safe, but for a mechanism the comment
  does not mention — AUTH's refusal while a session is bound — and the
  resulting limit, one *user* at a time, is written down nowhere. The
  contradiction is visible inside the same declaration: the ownership field
  twenty lines below exists precisely because several connections coexist.

  Three corrections to this caveat as first written, all found by measuring
  rather than re-reading:

  **The census was scoped narrower than it read.** "Eight other sites" was
  true of source + specs + reference docs. Tree-wide the phantom appears
  **19 times across 12 files** — the design and status docs carry the rest.
  Two of the nineteen are in `main.rs` itself: the session-table comment and
  the file header, both using it to justify the same decision.

  **"The live bound is a global 64" was wrong.** No 64 bounds this path.
  `srvconn_create_in` reserves a connection's credits against three budgets
  before it allocates — `SRV_CREDITS_GLOBAL` 256, `SRV_CREDITS_SESSIONS` 192,
  `SRV_CREDITS_DOMAIN` 96; a default-class connection costs 1, a bulk one 4
  ([[sub-kernel-srvconn]]) — and corvus's own `MAX_CONNS = 8` is corvus's.
  (When this caveat was first written the create was a plain `kmalloc` with no
  cap of any kind.) Where the 64 came from is unrecoverable; the nearest 64 in the
  header is `SRVCONN_PATH_MAX`, a *path length*. The shape is worth more
  than the number: **a stale constant does not stay in the note that quotes
  it — it gets reused as a premise next door**, where it names no constant
  and so survives every value-grep and every name-grep alike.

  **The premise is inherited, not merely repeated** (see Concurrency).
  #139 repaired the third dependent — `handle_auth`'s comment, the one that
  had just cost an outage — and left the two in `main.rs` untouched. Correct
  as a priority call; incomplete as a sweep, because both remaining copies
  still teach the next reader the same false thing.

- **Three verbs are fully specified and unbuilt, and the wire cannot say
  so.** `CORVUS-DESIGN.md` §6.4's table has twenty-one rows; eighteen have
  handlers. Verbs 2 (`CHANGE_PASSPHRASE`), 6 (`USER_DELETE`) and 9
  (`ROTATE_KEY`) carry byte-level payload formats and no implementation, and
  nothing in the table or the source marks them. A client written from the
  table gets `BadFormat` — the status for *malformed framing* — for a frame
  that was framed exactly as specified.

  The missing verb 2 is the sharp one: **corvus has no passphrase-change
  path.** The only verb that sets a new passphrase is `RECOVER`, which
  demands the 24-word paper phrase and rolls it. So a user who simply wants
  to change their passphrase must spend and replace their recovery phrase —
  and the design's own threat model has a row for "snapshot rollback after
  passphrase change", an operation nothing implements.

  Adjacent and smaller: the comment above the 9P dispatcher states that a
  `BadFormat` staged by the verb dispatcher "signals tear-down to the
  caller". True at two of the three staging sites — the version mismatch and
  the oversize payload, which set `tear_down_after_drain` explicitly — and
  **false at the unknown-verb arm**, which stages and continues. That is the
  one a real client reaches. A new fail-stop condition written on the
  strength of that comment would silently keep the connection open.

- **The file header describes a daemon four arcs younger than this one**
  (task #150, **still open, re-read 2026-08-16**). It states that storage is
  in-memory only and that filesystem persistence "lands once that tree is
  mounted" — persistence landed, and three of its loaders are boot-fatal. It
  marks the peer snapshot dead code awaiting the administrative verbs —
  those verbs landed, they deliberately refuse to read it, and a different
  handler reads it anyway to report file ownership. And the daemon prints
  its construction sub-chunk in the boot banner on every boot, so the
  staleness is not merely internal.

  Two additions from the re-read. The header **enumerates the verb set as
  five** — AUTH, SESSION_CLOSE, UNWRAP, USER_CREATE, WRAP — where fifteen
  exist; it is not vague, it is a specific wrong list, which is the kind a
  reader trusts. And it is the second of the two `main.rs` sites carrying
  the phantom kernel cap, using it to argue that per-connection sessions and
  a global session are equivalent. Every load-bearing claim in this header
  is now false, which makes it a better example than the caveat above of why
  a header is the worst place to narrate a chunk: it is written once, at the
  moment of least knowledge, and read first.

- **The recovery-failure table's bound is one entry per user plus one, and
  the plus-one is the whole point.** A flat per-user bound would let table
  exhaustion drop the fixed system subject and silently remove the rate
  limit from system recovery. This is recorded here because it reads like
  an off-by-one and is not.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)
