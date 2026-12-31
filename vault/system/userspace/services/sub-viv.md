---
id: sub-viv
type: sub
title: "viv: the container runner"
parent: moc-userspace
code: ["usr/viv/src/main.rs", "usr/viv/src/json.rs"]
audit: light
guarded-by: [inv-i43, inv-i23]
validated-by: [prose]
locks: []
design: ["docs/VIVARIUM.md"]
created: 2026-08-06
updated: 2026-12-31
---
## Purpose

`viv run <bundle>` is the **runtime** half of the OCI split — the runc
factoring, where image *acquisition* is a separately-owned sibling. It
consumes a pre-assembled bundle (a directory holding `rootfs/` and
`config.json`), builds the container's territory, and spawns the
entrypoint.

The claim that makes it interesting is what it does **not** hold:

> viv holds **no capability beyond the invoker's**.

`chroot`, `mount` and `chdir` are per-territory operations; the container
principal is the invoker's, with no `CAP_SET_IDENTITY` anywhere; no
hardware allowance is conferred; and it passes no spawn permission on, so a
plain session shell can run it. (Until 2026-08-18 it passed
`MAY_POST_SERVICE` to its diorama, which posted `/srv/viv-dio`; nothing past
login holds that permission, so an interactive `viv run` was refused at the
spawn. The channel is a private pipe pair now.) A container is a
*namespace*, not a privilege domain, which is what [[inv-i23]] means in
practice.

It is also the **only thing in the system that can declare a Linux
phenotype**. The manifest annotation is the declaration; the ELF byte is a
hint that may never decide.

## Contract

```
viv run <bundle-dir>          # bundle must be an absolute path
```

Exit status is the container's own, or 1 for a viv-side failure, or 2 for
usage. The manifest subset read from `config.json`:

| Key | Effect |
|---|---|
| `root.path` | the rootfs, absolute or bundle-relative |
| `root.readonly` | **parsed for shape, not acted on** — see Caveats |
| `process.args` | argv; `args[0]` is the entrypoint |
| `process.env` | becomes the container's entire environment: at most 64 entries and 32 KiB, a name of up to 63 letters, digits and `_` |
| `process.cwd` | must be absolute |
| `annotations["org.thylacine.net"]` | `"granted"` binds `/net`, and refuses the run where no network is mounted there |
| `annotations["org.thylacine.phenotype"]` | `"linux"` sets `SPAWN_PHENO_LINUX` |
| `annotations["org.thylacine.sigpipe-selftest"]` | `"yes"` — the bundle-scoped signal probe |

Every bound is checked here and fails closed; the kernel's own spawn and
env bounds sit *behind* these, so nothing relies on downstream rejection.

## Mechanism

**The assembly order is forced by capability mechanics**, and is the part
worth reading twice:

1. Parse the manifest; make a **private 9P channel** of two pipes; spawn
   the **per-container diorama** (`--vivarium <us>`) with the server ends as
   its fds 0 and 1; attach the client ends (`SYS_ATTACH_9P`, the Plan 9
   `mount(fd)` idiom) and mount the root over `/dio` in *our own*
   territory. No `/srv` name is involved, so nothing else can reach the
   diorama and two containers cannot collide. The attach passes flags 0: the
   identity cape is for a server whose ids mean nothing in the guest, and the
   diorama's are the guest's own.
2. **Pre-open every capability the container world needs as an fd**: the
   rootfs, the `/dio/proc` and `/dio/sys` subtrees, the trivial `/dev`
   leaves, `/env`, `/net` when granted, the container's `/tmp` source (below)
   and the diorama's `/proc/<pid>/ctl` kill channel. **fds survive chroot;
   paths do not.**
3. `chroot` to the rootfs — viv itself enters the container world, because
   nothing it still needs is path-reachable — then mount the held fds over
   the rootfs's anchor paths, `chdir`, and spawn the entrypoint with the manifest's set as its whole
   environment (the `T_SPAWN_EXT_ENV` tail), so it "inherits nothing the manifest does not name".
4. Wait by pid, then kill the diorama through the held ctl fd and reap it.

**viv's own `/env` is left alone (since 2026-12-31).** Until then viv made its own environment the manifest's: it listed
`/env`, removed every name in it and wrote the new ones. That is a path, and what a person has bound there is that person's:
after `bind ~/x /env`, or with a directory joined in front of `/env`, their files were removed. A leg of `viv-run` binds a
directory with a file there and looks for the file afterwards.

Step 2 is the whole design. Once chrooted, viv cannot name anything
outside the container, so every out-of-container resource must already be
in hand as a descriptor. The diorama's kill channel is the sharpest case:
its `/proc` path is unreachable post-chroot **and the container's own
`/proc` would not show it anyway**, because the diorama is deliberately
not a member of its own view. So an unopenable ctl on a *live* diorama is
fatal early, while the path-based kill still works — proceeding without
one risks waiting on an unkillable child.

**The container's `/tmp` is the invoker's own (2026-10-18).** A create through a
9P session is admitted only to the session's two ends (IDENTITY-DESIGN 9.7 M7),
so a rootfs `/tmp` on the system pool takes creates from system alone. Until
then the bake stamped every bundle's `rootfs/tmp` 1777, which let any user make
system-owned files there and gave every user of a bundle one shared `/tmp`.
`container_tmp` now walks the invoker's `/tmp` (for a user, ut's bind from the
home) down `/tmp/.viv/<rootfs path, lexically normalized>/tmp`, creating each
missing directory 0700 (create, then open: an existing one refuses the create
and the open decides), checks the leaf is a directory, and hands back its
`O_PATH` fd for the recipe to bind over the rootfs's `/tmp`. It persists across
runs, as the rootfs's own did, one per rootfs and invoker. A rootfs without a
`/tmp` anchor gets no bind. The leaf is 0700, not the old 1777: the create call
admits only the low nine mode bits, and the container's only principal is the
invoker. **`/tmp` is the one recipe mount without `MNOEXEC`.** The noexec verdict
follows the session, not the mount (`mount_noexec_covers_file` matches the source's
device instance, or one that took its place, anywhere in the Territory), and a system invoker's `/tmp` is on
the pool, the rootfs's own session, so a noexec `/tmp` would refuse every exec in
the rootfs; it keeps the verdict the rootfs's `/tmp` had. The git-net bundle's
push target moved from its `rootfs/tmp` to `/etc/gitnet`, since a file baked
into the rootfs's `/tmp` is now hidden.

**`/net` has to be a network.** The verdict above goes by device, so any other bind from the container's own disk would take
exec from that whole disk. `/net` can be one: a start with a network makes the directory in the pool, and it stays there when a later start has
none (no device, or a netd that never came up). viv compares the device of `/net` with those of `/` and of the rootfs (`mounted_apart`)
and refuses the run in words. Each other MNOEXEC source is held against the rootfs's device as well, a file bound over `/dev/null` too. Before that every program of a container with the grant was refused with EACCES. Seen on 2026-12-28 on
QEMU's Raspberry Pi, with a pool that had been started on `virt`.

**`/env` has to be the environment.** viv asks the kernel for the device behind it (`fd_devclass`, `E`) and refuses anything else.
A directory there is somebody's, bound over the name or uncovered by an `unmount /env`, and the container would be given what is in
it. The rule by device does not see that: a user's `/tmp` and home are a session of their own, and not the rootfs's.

**`/env` and `/net` have to be one directory each.** A union is mounted with all its members
([[sub-kernel-territory]], vote 247), and `mounted_apart` sees the first alone: a directory of the pool behind it would come
along under `MNOEXEC` and take exec from the rootfs. So viv counts how many mounts there are before and after its own
mount of each (`mounts`, the lines of its `/proc/<pid>/ns`, held open from before the chroot, since no path leads there
afterwards), and refuses more than one in words, before the entrypoint starts. It does not go by the names in the listing: a
directory joined under another name of the same place (`bind / /tmp/world; bind -a x /tmp/world/env`) is a member too, and stands
there under that name. The other sources are files or its own
diorama's, and `/tmp` goes in without `MNOEXEC`, so a union there takes nothing away.

**The phenotype declaration lands at exactly one call.** The diorama is a
native Thylacine server that happens to serve a Linux-shaped world, so it
spawns native; only the container's own entrypoint carries the manifest's
phenotype, and its descendants inherit it through rfork.

**^C reaches the container, not the runner, and the fix is two masks.**
`viv` runs as `ut`'s foreground job, so its process group is `viv` + its
diorama + every container Proc; the pts's `ISIG` cooks a `^C` into an
`interrupt` posted to that whole pgrp. The container's shell handles it, but a
native Proc with no handler and no notes fd dies of an uncaught `interrupt`
(LS-5's default) -- so before the fix the first `^C` killed `viv` and the
diorama, orphaned the container shell to init, and left two readers splitting
the pts. The fix is a mask and only a mask: `viv` masks `interrupt`
(`SYS_NOTE_MASK`, bit 0) at startup. The container needs nothing forwarded --
it is in the pgrp and receives the note directly -- and nothing leaks *into* it,
because a native child starts with a **zero** mask: `rfork_internal` copies a
parent's `note_mask` only when the parent is `PHENO_LINUX` (`kernel/proc.c`
`if (parent->phenotype == PHENO_LINUX)`), and the native exec-image reset zeroes
it regardless.

The tty family stays **unmasked** in `viv` on purpose, and each reason is
load-bearing: `^Z` (`tty:susp`) must STOP `viv` *together with* the container,
or `ut`'s `wait_pid(WUNTRACED)` on the job never sees the stop and the terminal
is never handed back; a hangup must end `viv` with the container; `^\`
(`tty:quit`) still kills the runner and detaches a running container, which is
what `docker run` does under SIGQUIT. The diorama has no such constraint --
nothing waits on it as a job -- so it masks **both** families: a server never
dies of a keystroke, and its lifetime is its channel's. This rests on a kernel
fact read rather than assumed: the terminate latch is armed at post *regardless*
of the mask, but both consumers (the EL0 tail and the #811 sleep predicate)
honour the per-thread mask, so a masked `interrupt` is neither delivered nor
unwinds a blocked `wait_pid`.

**viv's own words go to its standard error, or to the log.** `say` writes to fd 2 if viv was
born with one (`HAS_STDERR`, asked once at the start, since what viv opens later may get the
number), and through `SYS_PUTS` if whoever started it gave it no descriptors, as joey does.

**`spawn_raw` is deliberately not `process::Command`.** Command always
endows the parent's fds 0/1/2, and viv is routinely **fd-less** — joey
spawns its boot daemons with no fds and output rides `SYS_PUTS` — so the
endowment's handle lookup would fail the whole spawn. The cost is that
`spawn_raw` builds the `TSpawnArgs` record by hand, so every change to the
record reaches this literal too: the birth hold renamed the slot at offset 100
to `debug_flags` (2026-09-29), which viv leaves 0, since a container's
entrypoint is never spawned held. The build's mirror check compares the record's
definition in libthyla-rs with the kernel's ([[sub-kernel-syscall-abi]]); a
hand-built literal is held to it by the compiler, which refuses a field the
definition does not have.

**`stdio_born` is captured before any open**, and the reason is a real
bug class: viv's own transient opens recycle low fd numbers, so a late
`fstat(0)` can see the diorama's ctl fd sitting at slot 0 and mis-endow a
half-empty trio, which fails the whole spawn at the kernel's fd bump. It
is a fact about *how viv was spawned*, so it must be read when that is
still the only thing true of fd 0.

**The `/dev/tty` bind decodes the pts qid.** When fd 0 is a ptyfs slave
(discriminated by a flag bit in the qid, mirrored from ptyfs), viv opens
an O_PATH fd of the corresponding `/dev/pts/<n>` as the bind *source* —
the open fd 0 itself cannot be one, because crossing clone-walks the
source and an opened 9P fid cannot be walked. Not a pts (the boot gate's
console-inherited stdio) means the bind is simply omitted.

**The JSON parser accepts complete syntax and reads a subset.** Objects,
arrays, strings with the full escape set including surrogate pairs,
numbers, booleans, null — so any well-formed `config.json` parses and
unknown fields skip cleanly. Numbers are **syntax-validated and
discarded**, because nothing in the read subset is numeric. A parse error
fails the whole manifest: viv refuses to run a container it only partly
understood.

`json::selftest()` runs **before any container assembly** and gates the
run — the diorama's selftest-before-serve pattern, scaled to one parser.
It pins the real manifest shape, escape decoding, the depth cap, and six
malformed documents that must fail rather than half-parse.

## Data structures

`Manifest` — the extracted subset: root path, argv, env pairs, cwd, and
three booleans (`net_granted`, `pheno_linux`, `sigpipe_selftest`).

`Json` — a six-variant enum. `Num` carries no value, deliberately.

Bounds, all fail-closed: `CONFIG_MAX` 64 KiB, `ARGS_MAX` 64, `ENV_MAX` 64,
`PATH_MAX` 512, `ENV_NAME_MAX` 128, `ENV_VALUE_MAX` 3900, `DEPTH_MAX` 16
(against a hostile deeply-nested document exhausting the stack; a real
config's depth is about 3).

Env names are additionally restricted to alphanumerics and underscore.

## Concurrency

Single-threaded, no locks. The only concurrency it must reason about is
**its own child's liveness during the attach**, and the channel handles it
with no poll loop. viv drops its copies of the server ends before attaching,
so a diorama that dies (in its selftest, say) takes the last reply writer
with it; the attach's read sees EOF and the attach fails clean.

Containers run concurrently: nothing names the channel, and each run mounts
`/dio` in its own territory.

## Invariants enforced

- [[inv-i43]] — viv is where the phenotype is *declared*, and the
  declaration is a manifest annotation rather than an inference. Absent,
  or anything but `"linux"`, yields native: a bundle written by a tool
  that knows nothing about phenotypes gets the safe default, and nothing
  is ever inferred into a non-default ABI.
- [[inv-i23]] — the container's authority is exactly the invoker's,
  bounded by the territory viv assembles. Every capability the container
  gets is one viv could already reach and chose to bind.

## Error paths

Every failure after the diorama spawns **kills and reaps it**, so no
half-container daemon outlives the run. Before the chroot the kill goes
through the diorama's `/proc/<pid>/ctl` path; after it, through the ctl fd
pre-opened for exactly that. A diorama that already died is reaped either
way.

Every message goes through `say`, which shows each control character as `?`: a
bundle's manifest brings the names in them, and none drives the terminal.

Three error messages are unusually detailed, and each earns it:

- **the failed-attach message** points at the diorama's selftest line on
  the console, because a diorama that dies before serving is the likely
  cause and the attach alone cannot say why;
- **the failed-entrypoint-spawn message** re-opens `args[0]` with OEXEC
  and reports whether *that* passes. OEXEC runs the same leaf permission
  gate and Dev open the spawn-time resolve runs, so a failed spawn with a
  passing OEXEC open points past resolution — it names the failure class
  for the operator rather than handing them an rc;
- **the failed-recipe-mount message** names the anchor and the kernel's
  errno: `ENOENT` says the rootfs has no such anchor, `ENOTDIR` (Plan 9's
  `Emount`) says the anchor has the wrong type (a directory where a device
  leaf needs a file, or the reverse), and any other refusal is given by its
  errno's text alone. It used to call every refusal but `ENOTDIR` a missing
  anchor, which a full mount table or a cycle is not (audit round 1 F2,
  2026-10-19).

A non-zero container exit is reported with `stdio_born`, the phenotype,
the entrypoint and the pid. Until that line existed, "the container
failed" and "viv failed" looked identical from outside, and neither said
whether the container had anywhere to write — a healthy container with
`stdio_born=false` looks exactly like one that never ran.

## Performance

Not a hot path: one process, a bounded manifest parse, ~15 opens, ~10
mounts, two spawns. The diorama poll is up to 50 iterations at 100 ms, cut
short the moment the child is seen dead.

## Prosecution

What a change must re-establish:

- **that every out-of-container resource is opened before the chroot.**
  Adding a bind whose source is opened after is a path that silently
  cannot resolve;
- **that `stdio_born` is still read before any open**;
- **that the phenotype is set on the entrypoint spawn only** — putting it
  on the diorama would make a native server decode Linux numbers;
- **that every post-spawn failure path reaps the diorama exactly once**;
- **that new manifest fields are bounded here**, not left to the kernel.

## Seams

- **`viv pull`** — image acquisition, the separately-owned v1.x sibling.
  The v1.0 bundles are host-baked into the pool by the build script.
- **The sigpipe selftest is a bundle-scoped test facility**, and it exists
  because it is *the only way a v1.0 Linux guest can cause a catchable
  signal at all*: `kill` and `tkill` are not translation rows, and `clone`
  admits only the fork and vfork shapes, so a guest can reach neither
  another Proc nor a peer thread of its own. Handing the entrypoint a
  reader-less pipe at fd 0 makes its own `write()` post `pipe` — a SIGPIPE
  the guest inflicts on itself, synchronously, with no second Proc timing
  anything. It confers no authority: viv is the parent and already holds a
  kill channel, which is strictly stronger.

## Caveats

- **`root.readonly` is parsed and not enforced.** There is no read-only
  bind flag, so the FS permission model — a SYSTEM-owned bake versus a
  non-SYSTEM invoker — is the whole enforcement. A bundle that sets it
  gets no additional protection from viv. Documented at the parse site
  rather than silent, but a manifest author would reasonably expect
  otherwise.
- **The reason the sigpipe selftest exists was stated wrongly once and
  fixed.** It used to be justified as "clone is not a table row", which
  the clone row's landing quietly falsified *without breaking anything* —
  the conclusion survived on a different premise (the row admits neither
  CLONE_THREAD nor a shape that reaches another Proc). The corrected
  reasoning is at the site.
- **A `/dev/tty` bind is omitted, not faked, when viv has no pts.** The
  container then has no `/dev/tty`, which is correct and can surprise a
  program that assumes one exists.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)
