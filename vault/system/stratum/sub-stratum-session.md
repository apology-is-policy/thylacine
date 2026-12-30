---
id: sub-stratum-session
type: sub
parent: moc-stratum
title: "The per-user encrypted home — a second stratumd, and the DEK's lifetime"
code:
  - usr/login/src/main.rs
  - "stratum: src/cmd/stratumd/proxy_9p.c"
  - "stratum: src/cmd/stratumd/dataset_pattern.c"
  - "stratum: src/cmd/stratumd/corvus_notify.c"
audit: hard
guarded-by: [inv-i1]
validated-by: [prose, gate-interactive]
locks: []
abis: []
design: ["docs/IDENTITY-DESIGN.md section 9.9", "docs/CORVUS-DESIGN.md"]
created: 2026-08-02
updated: 2026-12-30
---
## Route to the console renderer's place channel

login routes `halcyon`, the console renderer's inline-media place channel
(HALCYON.md 14.7.2), beside the thirteen resident names unless it would start
the session compositor on a successful authentication, that is unless the
image has the session lever and login was not passed `--no-session`
(`private_service_registry(console_place)`). The lever and the flag are read
before the view is made and before anyone authenticates, so a login that
would start the compositor routes the thirteen only whatever happens next: when
authentication fails, when it serves `!recover`, and when the compositor
fails and it runs its fallback shell. Among the routed logins are the console
getty's on an image without the session lever and joey's seeded boot logins
(`--no-session`), whose shells run a fixed script on pipes: login does not
know whether it sits on the console. The renderer's posting is a trusted one (joey spawns
it with MAY_POST_SERVICE), which a route may resolve; a capability-posted
`halcyon` would be refused. The route is not authority and adds no gate: the
place channel has no peer gate and serves one connection at a time, so any
process of a login that routes it can hold its slot, fill its accept backlog or
place into the console transcript. No process of a login outlives it
(`dec-2026-12-25-logout-ends-all`), so none keeps that reach against the next console user. A session compositor's panes use
the session's own `halcyon-<user>`, a local posting and never a route, and
`view` without that address finds no console channel there, also when the
image runs halcyond as the console renderer; the fallback shell of a session
whose compositor failed has no inline media. In a login that routes the name,
the route is offline where no console halcyond posts it, and the reservation
means that login's processes cannot post `halcyon` themselves; a session
compositor's login reserves nothing. The console shell's side is witnessed by the two gates that
show a picture on the console renderer (ls-gfx-jpeg, ls-gfx-inline-view); the
session's by `tools/interactive/ls-halcyon-session-route.exp`, on an image
that runs both the console renderer and the session compositor, so that the
name is posted while the pane asks: the scenario runs `stat` in a pane and
reads the exit status off the Instrument bar's log line, and a posted
resident route stats where the posted `/srv/halcyon` does not. On a session
image whose console is aurora's nobody posts the name and the scenario runs
reduced: the failing stat shows only that the session's view does not route
the name (a routed name stats while its service is offline), and the pass
line says so. On any other image it SKIPs and names its bake;
docs/agent/GATES.md lists the images a whole-fleet run needs. This is a login-policy
update the operator ratified on November 13
(docs/SRV-SESSION-REGISTRY-DESIGN.md, the November 12 paragraphs).

## The session starter and the line to the Mac (November 14)

login starts every session's program, ut or `halcyond --session`, through newns
([[sub-newns]], vote M13). The spawn is unchanged but for its program: newns is born with the
user's identity, the shell's cap mask, the session's perms and descriptors (consctl at fd 3 on
the ut path). It mounts `/srv/mac` at `/mnt/mac` as the user, then execs the program in place,
and the exec keeps all of that. Before the spawn login makes the empty directory `/mnt/mac`,
since it owns the pool root and newns cannot create there. `mac` is the thirteenth resident
name, so the session's open reaches the driver's post ([[sub-mac-line]]) and no session program
can shadow it.

## Resident cancellation route (October 2)

Login's fixed resident service map now includes `tapestry-interaction`, so a
session cannot shadow the cancellation coordinator with a locally posted name.
The route is not authority: Tapestry requires an exact normal-renderer
reservation and fresh kernel peer stripes. It charges one session connection;
D7's 16 per-session / 48 combined / 64 global limits remain unchanged.

## D7 concurrent sessions (October 1)

Before AUTH, login replaces `/srv` with a private factory-created view and
closes the boot source descriptor. Its shell, proxy and Halcyon inherit the
view but never the factory role. Each login has its own home service name,
including two simultaneous logins for the same principal.

The coordinator now holds one proven DEK lease per (ctl connection, dataset),
bounded to 64 pairs. A second connection must successfully UNWRAP and match
the existing key; an unlocked dataset is not evidence of its authority.
Only the last lease release removes the key. Provisioning reserves lease
capacity before creating a dataset; table exhaustion cannot publish an
unleased key. These fixes are in Astra's isolated Stratum checkout/branch,
`stratum-astra`, `codex/astra-session-dek`, not yet in shared Stratum main.

A real logout regression exposed dirty data left behind after key eviction:
the next whole-pool fsync failed ELOCKED, including unrelated Corvus writes.
Eviction now drains buffered writes under the filesystem's exclusive lock
before removing the key. Explicit failure preserves the key and lease for
retry. Connection destruction retains the existing best-effort eviction
policy: failed final eviction can leave a key resident; this is not claimed
as qualified storage-failure recovery; see [[seam-stratum-final-eviction-failure]].
Successful drain is not a commit barrier.

Real CPU1 checks now cover three overlapping users, two simultaneous logins
for one user, surviving-home access after one logout, and twenty distinct
login/logout cycles. Haul posting and encrypted reading also pass with three
users held live. Evidence: `work/oct1-srv-sessions/`.

## Purpose

Give each logged-in user an encrypted home that only their session can
read, without `login` ever holding the key and without the two users'
sessions being able to name each other's data.

## Contract

**The home proxy holds `CAP_TCB_DIAL` (U, 2026-09-23).** The proxy dials
byte-mode `/srv/stratum-fs`, a TCB service, which since (U) requires that
capability ([[sub-kernel-devsrv]]). login confers it in the proxy's spawn
`.caps(...)`, one hop, exactly as it confers `MAY_POST_SERVICE`.

**This is the case that forced the gate to be a capability rather than an
identity check.** The proxy runs AS THE USER on purpose -- that is the whole
mechanism by which the coordinator attributes the user's home files to them --
and the user's own shell is the same principal, spawned by the same login. No
owner+mode rule can admit one and refuse the other; only a capability can
([[inv-i22]]). The shell's `SHELL_CAPS` omits the bit, and capabilities never
grow after creation (I-2), so nothing the user runs can acquire it.

**But the capability alone was not enough, and that is the (U) F1 finding.**
Holding the key is only half the problem; the other half is that the key-holder
must not be puppetable by a peer wearing the same identity. `devproc_debug_-`
`authorized` admits the OWNER, and the proxy's owner is the user -- so the user's
shell could debug-attach the proxy and drive its live coordinator transport,
reaching the system store with no capability at all. The front door was locked
and the side door stood open. Closed by login passing `T_SPAWN_PERM_SEAL` (NOTRACE + NODUMP)
(bit 9) on the proxy spawn, so the kernel stamps `PROC_FLAG_NOTRACE` before the
proxy's first EL0 instruction; the bit's placement and its deliberate lack of a
grant gate are in [[sub-kernel-syscall-dispatch]].

**Spawn-time, not a self-call, and the difference is a real race here.** A proxy
that sealed itself with `SYS_SET_TRACEABLE(0)` would be attachable between exec
and the call. The Proc able to use that window is not hypothetical in a login
session: a second login, or a process the user backgrounded in a prior session,
is already running as the right principal when the new proxy appears.

**The caveat to carry, because NOTRACE does not cover it.** Only the debug route
is closed. The planned `/proc/<pid>/fd/` surface (deferred in `kernel/devproc.c`,
in the header comment enumerating the per-pid files) would be gated on the OWNER
axis, and an owner-gated fd
listing reopens the same reach by a different mechanism -- dup the proxy's live
coordinator fd instead of attaching to the proxy. That surface must gate on more
than the owner axis, and this dossier is where the requirement is recorded
because the proxy is the asset it would expose.

**And `/proc/<pid>/fd/` is not the only one -- the class is "owner-gated per-pid
file", and it has a second member already named.** Enumerating the per-pid files
by their gate rather than by their purpose (self-audit, (U) F1): `mem`, `regs`,
`fpregs`, `wait`, `kregs` and `kstack` take the DEBUG gate, which is what makes
NOTRACE sufficient today. But `environ`, `sched`, `imperium` and `status`'s
`cpu_ns` take **owner-or-`CAP_HOSTOWNER`**, and `maps`, `cwd`, `exe`, `status` and
`cmdline` are readable by every principal but `none` (the dump seals still cover
`cmdline` and `maps`), so the user's shell reads all of them on the proxy right
now. None leaks anything today: `environ` is
empty because envp pass-through does not exist at v1.0 (no spawn record tail
carries an environment), and the rest are names, addresses and counters.

The one to watch is `environ`. **When envp pass-through lands, anything login puts
in the proxy's environment becomes readable by that user's own shell** -- so the
proxy must never be handed a secret that way, and `haul`'s `--token-env` is
precedent that we do sometimes pass secrets through the environment. Recorded here
rather than at the envp work, because the requirement belongs to the asset.
(The owner being able to KILL the proxy is expected, not a hole: [[inv-i26]] makes
kill two-axis, and a user may always end their own session.)


At login, in order:

1. `provision-dek` — idempotent ensure-home. The coordinator folds EEXIST
   into OK, so a returning user is a no-op and the home root is born
   user-owned 0700.
2. name → id bridge — enumerate `/ctl/datasets` and match the user's name.
3. `install-dek` — the coordinator UNWRAPs the home DEK into its live map.
   **The lease is conn-bound**, so login's `/ctl` attach must stay open for
   the whole session.
4. spawn the per-user proxy, attach `ds:<user>`, mount at `/home/<user>`.
5. make `/mnt/mac` and start the session's program through newns (above).
6. … session …
7. `evict-dek` — zero and remove. Conn-destroy auto-evicts too; explicit
   eviction zeroes promptly. login says what the server answered: `dek
   evicted`, or `dek NOT evicted` behind the tail of the server's events. The
   key may then still be in memory, and the server tries again as the `/ctl`
   connection closes and with every later lease operation. No scenario may
   see the second line (`lc_never`, tools/interactive/lib.exp).

Each `/ctl` verb is **one Twrite of an exact-length payload**. A partial
write is a partial payload and therefore EINVAL — a short write is a hard
failure, never resumable.

**What a session's programs inherit** (`seed_session_env`): login writes `HOME`, `USER`, `PATH`,
the two paths that git needs and `OPENSSL_armcap` into its own `/env` before it starts the
shell. `PATH` names the directories that the shell searches (`PROG_DIRS`, [[sub-utopia-eval]]),
in that order; a host test of [[sub-libhalcyon]]'s compares the two. No credential goes there:
every program of the session gets a copy.

## Mechanism

**Logout under an elevated shell (2026-09-17).** Login arms the kernel's
session-leader hangup path so exiting the session terminates its remaining
shell peers. Namespace references are dropped at process exit, permitting the
home-server shutdown to finish rather than waiting on unreaped Territory
references. The restored cross-user arm of `ls-imperium` checks actual
michael logout followed by cora login, not just a return to the first shell.


**The echo mask is set BEFORE the prompt is written, never after**, and the
ordering is the whole mechanism — there is no window to lose.

A sender that reacts to the prompt string — an expect script, a paste, a fast
typist — puts bytes on the wire inside *any* gap between the prompt and the
mode flip. In that gap echo is still **on** from the username read, so the byte
is **rendered on the trusted path**; then the flip discards it, because a mode
change starts a fresh line by design. Two failures from one race: a visible
passphrase prefix, and a truncated read that surfaces as **a plain
authentication failure**.

That last part is why ordering rather than narrowing is the fix. The symptom is
"wrong password" — indistinguishable from actually typing the wrong password —
so the defect has no diagnostic signature of its own and could not be found from
a report.

**On a screen the login is a page** (`founding::page`, [[sub-founding]]): the band, the two prompts with the words that they have on a
line, and under them what login had to say last. `tell` puts it there: a login that is refused ends, and the next
one draws its page over everything but that. It goes when a passphrase has been typed or a recovery begins; an Enter alone
asks for the name again in the same login and leaves it. What a recovery leaves for the logins behind it (which phrase opens
the account, or that both are to be kept) goes under that by `keep`, and stands until a session, the next recovery or another window size, whatever login is refused
before. A recovery begins with pages of its own and cannot know what stood there: one whose phrase is refused says itself
that the other of two phrases may be the right one, which is true for everybody (`THE_OTHER`). All of it is one `Glass` (`GLASS`), a static, because it is
needed wherever login has something to say. `screen` is asked only where login has the console's control descriptor
(`CONSCTL`), so a login on a terminal of its own or on a pipe has lines. The page goes before any session begins, a graphical
one too. After the end of the session's leader the screen is cleared, and once more when its home is detached, because a
program that outlived the leader may have written until then: not when the machine is closing, whose own words stand there, nor
when login has just told something. The scrollback stays (`page::AWAY`): it has the start's lines for whoever reads the
serial port. Every page of `!recover` takes it along (`page::WIPE`), since a phrase is on one of them.

**The log says when login asks.** `login: asks for a name` goes to the log (`t_putstr`, not the console) just before the username
prompt, each time. The Mac app reads it ([[sub-founding]], [[sub-mac-app-machine]]).

**A refusal names the keys that are not text.** Nothing of a passphrase is echoed, so an arrow
key, a function key or Alt in it goes unseen, and the refusal reads as a wrong passphrase. When
the name or the passphrase held an ESC byte, login says so under `login incorrect`; not on a
system without an owner, where no passphrase is right.

**The username prompt above it already had the ordering right.** A correct
instance and an incorrect one, adjacent, in one function — which is how the
wrong one survived review: the pattern is visibly present in the file.

**`login` never holds a raw DEK.** It forwards only the opaque 33-byte
corvus session token; the coordinator does the UNWRAP and WRAP through its
own corvus connection. So the most privileged process in the session
handles no key material at all.

**The home is served by a second stratumd, run as the user.** `login` does
not serve it directly. It spawns `/bin/stratumd --role client` **as the
user**, so that proxy's connection to the boot coordinator carries the
*user's* `SO_PEERCRED` and the coordinator stamps the user as owner of
everything created through it. The proxy posts `/srv/home-<user>` in the
session namespace; login attaches that and mounts it. The shell inherits
the bind, because `territory_clone` deep-copies the mount table.

**The proxy is a raw-frame relay with one gate.** It reads whole 9P frames
from upstream and forwards them to the coordinator, except that on
`Tattach` it parses the `aname` and matches it against
`--datasets-allowed`. A refusal is emitted upstream as `Rlerror(EACCES)`
and the coordinator **never sees the frame** — its fid table stays clean.
Refuse, don't defer.

The aname parser is the trust boundary and validates accordingly: empty and
`"/"` refused uniformly; oversize refused; and **every control byte**
(`< 0x20`, `0x7F`, NUL) refused — because an admitted dataset name flows
into `/ctl/events`, which is line-oriented, making a name with an embedded
newline a log-injection vector. UTF-8 multi-byte passes through unchanged.
The wrapper is the right gate for wire-derived input precisely because the
matcher delegates name-side validation to its caller.

**The downstream peer check defends against socket squatting.** With
`--coordinator-uid` set, the proxy verifies the *dialed* socket's peer uid:
a malicious local user could pre-bind a fake socket at the configured coord
path before the real coordinator starts. Fail-closed on resolution error,
and additionally refuse a `(uid_t)-1` sentinel that arrives alongside a
success return — which cannot happen on Linux or BSD, and is pinned so a
future platform shim cannot slip through.

**`--single-session` is the teardown.** The proxy serves login's one attach and exits
when the last hold on it goes: login's own, a program's, or that of the kernel's closer, which
sends the closes of programs that were ended. The image cache holds no session alone
([[sub-kernel-ninep-attach]]). login then reaps the proxy and says `home proxy reaped`. Since
2026-12-25 the wait has a limit: after `HOME_LET_GO`, ten seconds, login ends the proxy and
says that instead, which every scenario takes for a defect (`lc_boot` in
`tools/interactive/lib.exp`). `login` runs as `PRINCIPAL_SYSTEM` and holds none of the kill axes (owner /
`CAP_HOSTOWNER` / `CAP_KILL`) against a user-owned Proc, but a note to one's own child
needs none of them, whoever owns the child ([[inv-i26]]). With the proxy goes only the transport:
the kernel marks the session dead, and what still holds a file of the home gets errors. No write
is lost, because login attaches the home strictly: only a loose session holds writes back in the
kernel ([[sub-kernel-ninep-dev9p]]), and the proxy answers a write when the coordinator has. The key's eviction and the next login come after it in every case. The
same end takes a proxy whose home was never attached; one that has ended by itself is
noticed at the next try, and the wait for its service with it.

login confers `MAY_POST_SERVICE` on the proxy by the one-hop delegation it
holds from joey, and does **not** confer console trust.

**Logout is enforced from the other side too.** Each per-user stratumd
subscribes to corvus's notify socket; when corvus emits `SESSION_CLOSED`
for a matching user, the daemon sets its stop flag and tears down — drain
in-flight writes, unmount, exit. `stm_fs_unmount` → `stm_sync_close` zeroes
per-dataset DEKs, and the process exit takes the rest with it. That
process death **is** the structural mitigation: the DEK is gone because
its holder is gone, not because someone remembered to wipe it.

The notify consumer is tolerant by default: an EOF starts a 30 s window and
a reconnection within it continues the session; otherwise it falls back to
strict behaviour (immediate stop). Its parser bounds every length field and
applies the same control-byte refusal to the user string.

## Data structures

`HomeSession` holds what logout must undo: the proxy `Child` (reaped), the
mount, and the `/ctl` attach whose lifetime *is* the DEK lease.

`aurora-push`, which login runs as the user before the shell, is sealed like the proxy: it has the
console and the home, and as login's own child no login session's number, so a program that another one of
the user's made of it with a debugger would have outlived every logout.

## Concurrency

The proxy is one thread per upstream connection, strictly request/response
— it forwards one frame and waits for one reply. The notify consumer is one
dedicated thread per daemon with SIGINT/TERM/HUP/QUIT blocked at entry,
cooperating through the same stop flag the accept loops watch.

## Invariants enforced

[[inv-i1]] — user-vs-user isolation, by three gates in series: the proxy's
allow-list (which aname may be *requested*), the 0700 owner (kernel rwx),
and the installed DEK (an un-unlocked dataset attach is inert).

The absence of ambient authority (the I-22 property; no registry note yet —
the capability surface is unswept) is what forces the cooperative-teardown
design above.

## Error paths

On a system without an owner corvus answers every AUTH with status 9, and login says that nobody
can log in yet instead of `login incorrect` ([[sub-founding]]).

Any failure to bind the home fails the login — a home that cannot be bound
is a failed session, not a degraded one. If the proxy never posts its
service, login ends it and reaps it. If it ends before the home is attached, login says that and
does not wait out its bound.

`!recover` asks for the name and the phrase in sight, because 24 words cannot be typed blind, and
wipes the screen and its scrollback once the phrase is read. The words may come over several lines: a backspace does
not go back over the edge of a screen, so in one long line the eye would see another phrase than login. The new
passphrase is typed unseen, twice. corvus answers with the new phrase and has saved nothing. The first start's
own code shows it (`founding::confirmed`, [[sub-founding]]): it stands there until two of its words come back
right, is wiped like the old one, and only then login sends the commit, on the same connection
([[dec-2026-12-25-recovery-in-two-steps]]). An Enter typed while corvus was at work does not take the phrase away,
and the end of the input commits nothing. A read that fails is tried again: on the console it says that
another program holds the one reader's place. After three seconds login says so once, and that the machine
can be switched off, for nothing is changed yet.
What login says when it breaks off depends on the place. Before the commit nothing is changed, whatever
went wrong: a refusal names the phrase, the user and the rate limit in one line, so that a guess learns
nothing, and status 6 says that the keys could not be made. After the commit was sent, status 6 or no whole answer leave
the file of the passphrase new or old, and that of the phrase too, in that order: the person keeps both phrases, one of
which opens the account, and tries the new passphrase before the old one; the log's line says to keep both as well. Any other status says that another
recovery with the same phrase came first. After a success login says that the old phrase does not open this account
any more, and that whoever set the machine up keeps the phrase of its first start: the system's own identity was
wrapped with it, and a user's recovery leaves that wrap alone.

## Performance

Bounded retry with a 1 ms torpor yield between attempts while waiting for
the proxy's post — busy-spinning would starve the very proxy being waited
for on a single vCPU.

## Prosecution

- The `/ctl` attach must outlive the session; the DEK lease is bound to
  that connection and closing it early evicts the key mid-session.
- A new proxy-forwarded op that can name a dataset needs a gate in the
  wrapper, not in the matcher.
- The control-byte refusal must stay in the parser. Any name that reaches
  `/ctl/events` unvalidated is a log-injection vector.
- `--datasets-allowed` must never be empty in a Thylacine deployment; the
  opt-in exists for tests only and produces an open relay.
- login must not acquire a kill axis over user-owned Procs to "simplify"
  teardown. That would trade a cooperative protocol for ambient authority.

## Seams

[[seam-proxy-coord-eof]] · [[seam-stratum-notify-peercred]].

## Caveats

- The bounded connect timeout in the proxy's coordinator dial degrades to
  an **unbounded blocking connect on Thylacine**: pouch's `fcntl` is ENOSYS
  and its sockets are synchronous-blocking by design, so the non-blocking
  path is skipped. Correct, just unbounded — accepted because the `/srv`
  connect-walk is a fast local open.
- v1.0 handles only `SESSION_CLOSED`; `USER_KEY_ROTATED` and
  `ADMIN_FORCE_EVICT` extend the same parser later.

## Provenance

[[chg-2026-08-02-stratum-sweep]].

[[chg-2026-08-16-seven-small-surfaces]] records this interval.

## login masks the identity capability on every session spawn (2026-09-05, KT-1 C-F1/C-F7)

`Command` defaults to `cap_mask: !0` -- a child inherits every capability its
parent holds -- and login holds `CAP_SET_IDENTITY` (it is the one principal-
stamping act on the seat). Until 062efe18 login masked only its `ut` spawn,
so `halcyond --session`, every kaua-term it spawned, every shell in every
tile, and `aurora-push` (which parses a user-controlled file) ran with the
setuid-equivalent: a program in any tile could spawn as any user. Now every
`Command::new` under login carries a mask: stratumd `T_CAP_CSPRNG_READ`,
aurora-push `0`, `ut` and `halcyond --session` `SHELL_CAPS` (LOCK_PAGES |
CSPRNG_READ); the session compositor masks `!T_CAP_SET_IDENTITY` again on
each tile spawn (the second hop's own guard), and the kernel intersects, so
both hops are monotone. Witness: `/bin/caps-probe` in a session tile -- a
plain spawn succeeds, the same spawn with an identity request is REFUSED.

**The compositor is SEALED as of 2026-09-24**, for the same reason the home proxy is
and by the same bit. `halcyond --session` runs AS the user with the shell's own cap
mask, and it masks its tile children with `!CAP_SET_IDENTITY`, which spawn intersects
against its own set -- so every tile program's caps equal the compositor's EXACTLY and
the I-39 cover rule admits all of them. Unsealed, any tile could have debug-attached the
compositor and taken its `MAY_POST_SERVICE` (impersonating `/srv/halcyon-<user>`), its
`SESSION_HANGUP`, and every other tile's surface share. Sealing it does NOT seal the
tiles: they are SPAWNED, and the seal crosses no spawn (nor, until decision A lands,
any fork). The session shell `ut` is
deliberately left unsealed -- see the census at `CAP_TCB_DIAL` in `caps.h`.

## login degrades to the console shell when the compositor cannot start (2026-09-07)

**The session has a memory account of its own (MM-1c, vote 58).** Login makes it with
`t_account_child` before it binds the home, and a failure refuses the login. Login holds its
control and stays alive for the session. The home proxy, `aurora-push`, the shell and
`halcyond` are born under it with `Command::account`, so a session's memory is counted
separately from the machine's and from the next login's ([[sub-kernel-accounts]]).

[[seam-login-halcyond-fallback]] is now **closed**. A session-lever image
(`/lib/halcyon/session == "on"`) booted console-mode was a real lock-out:
`THYLACINE_DISPLAY=console` drops the GPU stack, so tapestryd never starts, but
the pool still carries the lever, so login spawns `halcyond --session`, which
finds no compositor and exits 1. Pre-fix login treated that exit as a clean
logout and returned -- so joey's getty respawned login, which re-ran halcyond,
which failed identically: an endless login loop with **no usable shell** on any
box where the compositor cannot come up (console-mode, headless, a GPU that
never binds).

**A login that comes to nothing after the passphrase says so on fd 1** (`no_session`): one sentence for every
cause, with the cause in the log; on a screen it stands under the next login's prompts. The log is not on a graphical console
([[dec-2026-12-25-the-log-off-the-screen]]), and before that sentence the person would have been back at the
prompt without a word. In the seeded CI login fd 1 is the read end of a pipe and the sentence goes nowhere.

The fix distinguishes a bootstrap failure from a logout by the child's exit
status. For the `ut` path an exit is logout regardless of status (unchanged).
For the session path `session_failed = !status.success()` (a `wait()` error also
counts as failed) -- a **clean** last-tile logout returns 0 and returns to the
getty prompt unchanged, but `session_halcyon && session_failed` prints `login:
session compositor unavailable -- console shell fallback` to the log, tells the
person on fd 1 that this is a text session, and degrades to the console shell for that seat. A machine that
is being shut down ends the session with a status of its own and would refuse the shell, so `/ctl/power` is
looked at first (`machine_is_closing`) and login goes on to the logout without a word. The fallback **reuses the already-constructed
`shell_cmd`** -- the default no-lever image's exact path, built above with
`CONSOLE_OWNER`, the consctl fd, `--home`, the stamped user identity, and the
masked `SHELL_CAPS` (so **no new authority**, and in particular no
`CAP_SET_IDENTITY` leak -- it inherits the masking of the subsection above),
and it enters the same `/home/<user>` bind. `session_failed` covers both a
connect-fail and a mid-session compositor **death** (both yield a non-zero
exit), which is why the fix already satisfies the run-40 F2 [P3] "a mid-session
death should degrade too". Witnessed console-mode (a session-lever image booted
`THYLACINE_DISPLAY=console`): the fallback line, then an interactive `ut` shell
with an echo round-trip, and **no** second `Thylacine login:` prompt.

