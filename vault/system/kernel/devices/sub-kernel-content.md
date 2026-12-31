---
id: sub-kernel-content
type: sub
parent: moc-kernel-devices
title: "Three Devs that own their bytes"
code:
  - kernel/devramfs.c
  - kernel/include/thylacine/devramfs.h
  - kernel/devenv.c
  - kernel/env.c
  - kernel/include/thylacine/env.h
  - kernel/test/test_env.c
  - kernel/random.c
  - arch/arm64/rng200.c
  - arch/arm64/rng200.h
  - kernel/chacha20.c
  - kernel/include/thylacine/random.h
  - kernel/include/thylacine/chacha20.h
audit: hard
guarded-by: [inv-i1, inv-i12, inv-i16, inv-i28, inv-i32, inv-i33]
validated-by: [prose, gate-smp]
locks: [lock-env, lock-random, lock-rng-dev]
abis: []
design:
  - "docs/ARCHITECTURE.md section 9.4"
  - "docs/ARCHITECTURE.md section 9.7"
  - "docs/PORTABILITY.md section 6"
created: 2026-08-02
updated: 2026-12-31
---
## Purpose

The boot filesystem, the per-process environment, and the random source. Three
Devs that do not present anything — they *are* what they serve.

## Contract

Both Devs' readdir records carry the entry's `d_type` at offset 21 beside
the qid type in byte 0 ([[sub-kernel-spoor]]): every `/env` entry is
`DT_REG`, a ramfs directory `DT_DIR` and a ramfs file `DT_REG`.

- **`/` (the boot ramfs)** — the files and directories a cpio archive shipped in
  the initrd, a static tree, read-only, every entry system-owned. It is the root
  the machine starts in, and the tree the first process is executed from. The
  root holds directories only: the synthetic mount points, `bin/` (every program
  and data file, joey among them) and `lib/` (the dynamic loader's)
  ([[dec-2026-09-25-initrd-bin-directory]]).
  Its bytes are memory, so `stored` answers yes and a user's read of a file goes
  to the length it asked for ([[sub-kernel-dev]]).
- **`/env`** — a directory of the calling process's environment variables. Read
  a name for its value, write or create to set, remove to unset, enumerate for
  the names. The mount is global; the names are always the caller's own. An
  open variable stays with the environment that opened it, so a descriptor
  handed to another process reads and writes the opener's variable: that is how
  the shell's `echo v > /env/NAME` sets the shell's.
- **`/dev/random`** — an endless stream of bytes nobody can predict, or an error
  if the kernel cannot yet promise that.

## Mechanism

**Everything else in this tree presents something that exists without it** — a
device's registers, a process's state, a server's files. These three hold the
only copy. That moves the hard questions off mediation and onto three others:
*what names this, how long does it live, and what happens when it is copied.*
Each answers all three, and their answers are opposites, because each answer is
forced by what the content is.

**The boot filesystem's content arrives from outside and can never leave.** A
bootloader places a cpio archive in memory; the kernel parses it once and builds
a table whose name and data fields are **pointers into that archive**. Nothing is
copied. The consequence is not incidental: the archive can never be freed. The
old intent to release it once the real filesystem mounts is blocked twice over —
by the shape of the table that reads it, and by the running system, which keeps
the initrd bound at `/bin` and inside the `/lib` union after the pivot
([[sub-stratum-boot]]). Identity is positional — an entry's name in the protocol
is its index in the table plus one, a directory's as much as a file's.

**The archive is a tree, and its order is part of its grammar**
([[dec-2026-09-25-devramfs-directories]]). Each entry keeps its parent and its
last component, and a directory must precede its contents: the load places an
entry only under a directory it has already placed, the rule Linux's initramfs
imposes by creating in archive order, and the order `mkcpio.py`'s sorted
pre-order walk emits. It was flat until B-1d found the flatness the hard way: the
build staged `lib/libc.so` in a subdirectory, the packer dropped it without a
word, and the dlopen witness skipped while the suite passed. So what the load
cannot place — a name that is absolute or has an empty, `.` or `..` component, a
component past the walk's bound, an orphan, a second copy of a path, a root entry
named like a mount point, a type other than file or directory — is **skipped and
counted, never silently**, and a kernel test fails the suite on any skip.

**A walk moves exactly as a 9P walk does.** A step looks among its own
directory's children only; `..` climbs one level, and the root's `..` is the
root. A step from a file fails, `..` included — the flat table answered `..` with
the root from anywhere, which was right only while every entry's parent was the
root. A listing emits one directory's children, and the resume cookie is the
entry's ordinal in one global order, so a directory's cookies are sparse but a
resumed read still neither repeats nor skips.

**And because that content is real, system-owned files, the boot filesystem
vouches that they may back executable pages.** Its Dev sets `may_back_exec =
true` (#217) — the I-12 provenance floor ([[inv-i12]]): a file-backed executable
mapping is admitted only if **both** the backing Dev carries this vouch **and**
the mount is not `MNOEXEC`. ramfs vouches for the same reason it preserves each
file's execute bit (Caveats) — it serves the binaries the machine executes from;
`/env`'s Dev deliberately does not, because it serves per-process variable text,
never code. It sets `may_back_mapping = true` beside it (operator vote 113,
2026-11-13): file mapping is opt-in too, and a Dev that backs exec must back
mappings. Its `content_versioned` answers yes for every file (vote 114): the
archive is baked and read-only, so an image of it is shared and cached. The vouch is the allowlist entry, not the enforcement: the check
lives on the exec/mmap path, and a Dev that forgot to set it would simply have
its files refused as executable backing, fail-closed.

**And because every entry is system-owned, the boot filesystem is the one backing
where per-file rwx is actually *enforced* at v1.0's start.** Its Dev sets
`perm_enforced = true`, and its `stat_native` stamps every entry — root directory
and file alike — `PRINCIPAL_SYSTEM` / `GID_SYSTEM`. The boot chain runs as that
same *un-elevated* `PRINCIPAL_SYSTEM` ([[inv-i22]]: the identity carries no ambient
authority), so it owns everything it traverses and passes the owner-rwx check,
while a non-system principal gets only the world r/x the archive's modes grant —
never write. That is why switching [[sub-kernel-perm]]'s enforcement on over the
boot FS cannot brick boot: the system that must traverse it is exactly the system
that owns it. devramfs has no `wstat_native`, so a chmod/chown on a boot-FS file
is always refused — correct, not a gap.

**The environment's content is the process's own, and its identity has to be
manufactured.** A variable is named by a **monotonically increasing id**, assigned
at creation and never reused, so a handle to a variable removed between a walk and
a read fails cleanly instead of resolving to whatever now occupies its slot. But
the id alone is not enough, because ids restart at 1 in every process while the
mount is global — so two unrelated processes' first variables would both be
"file 1" and *claim to be the same file*. Each environment therefore also mints
a **device number** (64 bits, from the never-wrapping minter every Dev instance
uses, [[sub-kernel-spoor]]), and the pair names the file. This is not tidiness: the
executable-image cache is keyed on exactly that pair, so without it executing a
path under `/env` could serve one process the contents of another's variable.
**A cache in an unrelated subsystem is what makes the identity load-bearing.** A
forked child gets a fresh device number with its copied variables, because a copy
is not the same file.

That stamp has a second consequence, and the Dev now declares it. Every other
Dev's walk preserves `(dc, devno)`, so "a directory inside a mounted tree carries
the tree's instance" holds — and the mount-table shed at pivot / chroot
([[sub-kernel-territory]]) reasons on it. `/env`'s walk does not: a Spoor inside
`/env` carries the *walker's* number, never the mount source's (the same fact
that puts `/env` beyond any `MNOEXEC` mount). So `devenv` sets
`Dev.devno_per_walker`, and the shed matches it on the device class alone.

**An open variable belongs to the environment that opened it, not to whoever
holds the descriptor** (operator vote 19, 2026-10-22, building the 2026-09-16
decision). A shell redirect is the case that forced it: `ut` opens `/env/NAME`
and hands the descriptor to `echo`, which holds a *copy* of the environment, so
resolving the caller on every write put the value in `echo`'s copy, where it
died, and left the shell's variable emptied by the open's truncate. Now the
open (or the create) takes a reference on its environment into the Spoor's
private slot, and every read, write and stat through it acts there; the
directory itself — a lookup, a listing, a create or removal by name — still
resolves the caller. The slot is owned **exactly while the Spoor is open**:
only this Dev's open and create set the open flag, and a Spoor clone clears the
flag while copying the slot, so a clone never owns what it copied and its close
drops nothing. An environment therefore lives until its process *and* every
variable opened in it have let go. A variable is held open by a descriptor, a
mount entry or a Loom registration, each bounded by its holder's table, and
never by a mapping: this Dev backs none (it leaves `may_back_mapping` unset, as
every Dev but dev9p and devramfs does; a map of a variable is refused with
`ENODEV`, an executable one with the exec floor's `EPERM`), because a cached mapping
would hold the environment past every descriptor and serve a changed value as
its old bytes, a variable having no version. The id needs the same care in the other
direction: ids restart in every environment and a copy keeps them, so a walked
variable that is not yet open (an `O_PATH` descriptor passed on) carries the
device number of the environment that resolved it, and an operation on it from
a process with another environment fails rather than reading that process's
variable under the same id; a 0-element walk from a variable resolves nothing
and keeps the number it had.

**The random source's content is manufactured on demand, and its lifetime runs
backwards.** Where the other two must make their bytes persist, this one must
make them *stop existing*. A served byte is zeroed in the buffer as it is copied
out, so it can never be handed to a second caller. Every refill re-keys the
cipher **from its own fresh output** and then erases the bytes it keyed from — so
the key that produced everything served so far is gone, and an attacker who
captures the state cannot roll it backwards. It has no identity at all: a single
unnamed stream, whose walk always misses, because there is nothing here to name.

**The environment is the one that is written to, and writing is where its shape
shows.** A value is stored in an allocation sized exactly to its length, so any
write past the end reallocates and copies; a short write over a longer value
keeps the tail, which is ordinary file behaviour rather than a special case.

**The environment's flat-block reader gained a second caller, and the rule
guarding it had to be rewritten because the new caller correctly violates it.**

The block read — the whole environment serialized in one span — was written for
the introspection device, which resolves an arbitrary process under the table
lock and is therefore **cross-process**. The block reader itself checks no
identity, so the rule attached to it read: *do not add a second caller without
carrying the gate.*

The second caller is the exec path's projection of the environment onto a new
image's stack, and it carries **no gate** — correctly. It projects a process's
**own** environment onto its **own** new stack, reaching nothing that process
could not reach by reading the environment device itself. The gate exists for
the case where **reader and owner differ**, which is the introspection device's
case and not exec's. There the gate is `devproc_extract_authorized`: owner or
`CAP_HOSTOWNER`, and not dump-sealed ([[sub-kernel-devproc]]).

**A rule stated as a mechanism is violated correctly by its first legitimate
exception.** "Carry the gate" names the remedy; the property is "reader and
owner may differ". Stated the first way, the exception looks like a breach and
the rule looks wrong — and the usual outcome is that the rule quietly stops
being cited.

The rewritten form demands an argument in either direction: a new caller is
same-process (no gate, and say why) or cross-process (carry the gate). **What is
forbidden is a caller that does neither** — which is a stronger obligation than
the original, not a relaxation of it.

**A spawner can name its child's environment, and the child is born with none
and adopts the one built for it** (2026-10-28, [[dec-2026-10-28-spawn-env]],
restated in [[dec-2026-10-29-spawn-env-r2]]).
The spawn record's environment tail ([[sub-kernel-syscall-abi]]) carries
NUL-terminated `NAME=VALUE` records, the same shape exec projects. The spawner
builds a detached environment from them with `env_from_block` before any child
exists, so a refusal makes none: a record with no `=` or a name the
environment's own create would refuse is `T_E_INVAL`, a value past 4096 bytes or
a 65th name `T_E_2BIG`. The first `=` ends a name. A later record for a name
replaces the earlier value in the earlier slot, which is what writing the file
twice does, so a repeat is never a second entry and never counts against the
ceiling.

A spawn with the tail forks its child with `RFCENVG`, so the child is born with
no group: never a copy of its spawner's, which a cross-process environment read
could otherwise see until the thunk ran. The child's thunk hands the built group
over with `env_install`, before exec projects it and before the child's first
instruction; a child with no group adopts it by compare-and-exchange, and the
built group's one reference becomes the process's. A process that already has a
group has it emptied and refilled under its own lock instead, the new entries
taking ids from that group's counter, past every id it issued; no spawn reaches
that branch now. **Swapping
the pointer would have been the simpler code and a use-after-free:** the
introspection device's flat-block read loads a process's group with no reference
and then takes its lock, so a reader that loaded the copy just before a swap
would lock freed memory. Refilling keeps the struct, its lock and its minted
device number where every reader already points. The install is only sound
while the thunk is the process's one thread, which is the only place it runs,
and while no open entry is bound to the group: an open binds the opener's own
group, and the child has opened nothing yet, so a refill would reach no handle.
A drained built group is freed with its one reference.

**The boot filesystem manufactures directories that contain nothing.** A mount
needs somewhere to land — a graft onto a path that does not resolve is not a
mount — and the boot root is a read-only archive, so a mount point cannot be
created the ordinary way. The root therefore synthesizes six empty directories
whose only purpose is to be mounted over. They are the reason the machine can
assemble a namespace before it has a writable filesystem. They live at the root
alone, and the load refuses an archive entry at the root with one of their
names, so a mount point never shadows a file and is never listed twice. The
refusal found the one collision the flat archive had carried since G15 added
`/env`: the native `env` utility, shadowed by the mount point for three months,
its `/bin/env` a directory. The archive now keeps every file in `bin/`, so no
staged name can meet a mount point's; the refusal stays, and
`devramfs.load_complete` names any entry it skips.

**Each of the three names its own things in its own space, and two of them hide a
sentinel inside it.** The ramfs separates its synthetic directories from real
entries **by magnitude** — a base so far above any possible index that the two
ranges cannot meet — and the environment reserves zero as both the free-slot
marker and the root directory, which is consistent only because real ids start at
one. This is the third distinct sentinel style in the area, after a reserved
value and a high bit ([[sub-kernel-hwcap]], [[sub-kernel-discovery]]).

**The random source refuses to serve rather than serve weakly.** Reads fail until
an *unobserved* strong source has contributed. That word is the whole design:
the bootloader-supplied seed is real entropy, but the boot-time address
randomization derives the kernel's publicly visible load offset from **the same
seed**, so it is entropy someone can partially observe. It is mixed in as
material — through a deliberately different avalanche function, so the two
derivations do not correlate ([[inv-i16]]) — but it does not count toward
readiness. Only the CPU's own generator, or a pull from a device, flips the gate.
The boot's two collections are the only ones that find these seeds: the boot
then wipes them from the tree ([[sub-kernel-dtb]]), and the collections of a
running system go without, which costs nothing, since the same bytes are in the
pool already.
Since vote 18 (2026-10-26) the gate is also the boot's: a pool still unseeded
after the boot's reseed from the devices stops the boot before any EL0 code runs
([[sub-kernel-boot-sequence]]), so userspace never meets the refusal, and
exec's `AT_RANDOM` draw fails the exec rather than serve zeros
([[sub-kernel-exec]]). A target with no source refuses userspace.

**On a Raspberry Pi 4 or CM4 the source is the BCM2711's own generator**
(`arch/arm64/rng200.c`, since 2026-12-28), for its A72 has no RNDR and there is no
host. `rng200_init`, from the Dev's init, starts it when it is off, so that its
warm-up (0x40000 bits, 262 ms at the vendor's clock) passes while the boot goes on; one
that already runs is left as it is, since firmware may be using it. The boot's reseed
waits up to 1 s in each of three tries, a reseed of a running system 10 ms. Five
rules, each with a case and a planted fault in `tools/test-rng200.py`:

- **All words or none.** The two failure bits of its status are asked before every
  word and once more behind the last. What came before a refusal is wiped.
- **No word comes again**, neither in one pull nor as one of eight that are kept of
  earlier pulls: the first of the last one, and one each that is taken anew at every
  2nd, 4th ... 128th. A generator that goes in a circle of up to 128 pulls is refused
  before it has gone round three times. Random words are refused as well, one pull of ten
  in 34 million, which costs a new start.
- **A refusal starts it anew**, both resets, its FIFO emptied and the threshold set
  again, and the caller does not wait for that: the next pull finds it well.
- **One that is only slow is left alone for the first second after a start.** A busy
  system reseeds more often than once in 262 ms, and starting it at each of those
  waits would keep it from ever giving a word.
- **Every wait ends**, by the clock and by a count of rounds for a clock that stands.

It is in no public manual: the registers are what four other systems' drivers agree on
(`docs/BOARD-MEMORY-DESIGN.md` section 15). Its count of all bits is not read, for
emulators differ in what it says. The kernel holds its page ([[sub-kernel-hwcap]]):
whoever has it knows, or picks, what the pool is seeded with. Only an emulator (QEMU
11.2) has run it so far.

**A reseed that gets nothing strong is said**, once for the first of a row, on the
console: `random: a reseed FAILED: ...`. The pool serves on, for its stream holds; but
whoever has read its state can follow it from there, and until 2026-12-28 nothing told
(the pull's result was dropped). RNDR counts as strong here as it does for the gate.
`kern_random.failed_reseed_is_said` takes the sources away and counts the lines.

**The CPU's own generator is RNDR (FEAT_RNG), and its capture idiom is
load-bearing.** Presence is probed once at init from `ID_AA64ISAR0_EL1`
bits[63:60] (a value `>= 1`) into a cross-CPU-read flag, which the boot banner
reports and `kern_random_rndr_available()` exports: the kernel suite's entropy
check reads it to name the failure it saw -- on a CPU with RNDR an unseeded
pool is a seeding bug, on one without a boot refusal that moved
([[sub-substrate-kernel-suite]]). A read of the RNDR register sets `PSTATE.NZCV` — `Z == 0` means it
returned fresh entropy — so the read is captured with a `cset` on `ne` and
retried up to ten times when the source is transiently dry, and the inline
assembly **must clobber `cc`**, because RNDR writes the flags and omitting the
clobber is a miscompile that reads a stale condition. Since the ChaCha20-stir
baseline RNDR is no longer the *sole* source: on an RNDR-less target (Apple
cores under HVF, the A72) the DTB boot seed, `CNTPCT` jitter and a device's
pull carry it — but where RNDR is present it is the unobserved strong
source that flips the readiness gate.

**The virtio-rng's pull is bounded twice, and each bound covers the other's blind spot.** The
host device completes asynchronously on another thread while the guest may be
spinning at native speed, so a fixed spin count can expire before a perfectly
healthy answer arrives — the bound must be **real time**. But a real-time bound
assumes the clock advances, so an unconditional iteration ceiling sits underneath
it for the case where it does not. Neither alone terminates correctly in both
worlds. On each way out behind DRIVER_OK the device is reset first and the queue freed after it (until 2026-12-31 the way out without a
page for the answer had it the other way round), and the page and the rings go back by `free_device_pages`.

**A pull that returns nothing but zeroes is rejected as a failure.** All-zero is
what a dead device or an incoherent transfer produces, and treating it as entropy
would be the worst possible outcome — so the source keeps its previous seed
instead. The retry budget differs by caller for the same reason: the boot pull
retries, because its failure leaves the whole system refusing to serve, while the
periodic top-up does not, because its failure falls back to a cheap re-key and
must never stall the caller that triggered it.

## Data structures

A fixed table of 1024 ramfs entries, each a name pointer, a leaf pointer (the
last component, a suffix of the name), a data pointer, a size, a mode (the file
or directory type plus the permission bits; setuid, setgid and sticky are
dropped) and the parent's index — the pointers all into the archive. The table
is a `struct ramfs_table` the Dev serves one of; the tests load crafted archives
into their own. A per-process environment holds
a table of slots, each an inline name of at most 64 bytes and a separately allocated
value of at most 4096, plus the id counter and the minted device number. The table
starts at 64 slots and doubles on demand to 256 (`env_grow`, operator vote 39): the
allocation runs outside the Env's lock, slot indices survive so the id order
`env_install` relies on holds, and a peer that grew first leaves its table in place. A
clone first grows to the source's size, and `env_install` takes the block's whole table,
so a committed spawn cannot fail. Legs: `env.table_grows`, `env.grow_after_a_peer`,
`env.install_any_size`. The clone's re-loop, for a peer that grows the source between its
unlock and relock, has no leg: only a peer landing inside that window can show it. The
random state is a cipher context, a 1024-byte output buffer, a count of bytes
remaining in it, and a countdown to the next strong re-seed.

## Concurrency

The ramfs table is built before secondary processors start and is read-only
afterwards — immutability again, as in [[sub-kernel-discovery]]. The other two
lock: [[lock-env]] guards one environment (peer threads of one process share it,
so there is no single-writer story), [[lock-random]] guards the cipher state, and
[[lock-rng-dev]] serializes the hardware pull.

The two random locks are **deliberately never held together**: the device pull
allocates pages and spins on a completion, so it runs entirely outside the state
lock, and the absorb takes the state lock afterwards. The device lock therefore
sits above the page allocator while the state lock stays a leaf — which is only
acyclic while no interrupt handler takes either, and both current callers are
ordinary process context.

The environment's lazy allocation is a **compare-and-exchange**, because two peer
threads of one process can both find no environment and both allocate; the loser
frees its own and adopts the winner's.

An install into an existing group is the one writer that empties a whole group. It holds
the group's lock across the empty and the refill, so a cross-process block read
sees the old environment or the new one and never a mix; the built group it
drains is reachable from no process, so its own fields need no lock.

## Invariants enforced

**[[inv-i1]]** — the environment is per-process content behind a global mount, so
the directory resolves the *calling* process, and no permission check is
involved: there is nothing reachable to deny. An open variable acts on the
environment that opened it, and another process reaches it only through a
descriptor that process passed on, which is delegation, as for any descriptor. The minted device number is what
keeps that isolation from being undone by an identity collision in a cache
elsewhere.

**[[inv-i16]]** — the deliberate decorrelation of the random seed from the
address-randomization seed, and the refusal to count shared entropy toward
readiness, are this invariant's other half: the offset is disclosed, so anything
derived from the same source must not be.

**[[inv-i28]]** — the boot root's synthetic directories are world-searchable
precisely so path resolution can traverse onto them and cross a mount; the
execute bit there is load-bearing, not decorative. An archive directory carries
the archive's own mode, so its execute bit is the build's to set — `build.sh`
pins `lib/` to 0755 whatever the host's umask, because every principal's search
crosses it on the way to the loader.

**[[inv-i32]]** — the environment's 64-variable and 4096-byte-per-value ceilings
are this invariant in its smallest form -- the spawn tail's parse applies the same
two, so a spawner cannot hand a child more than it could write itself -- and the ramfs table cap is the same idea
applied to a boot-time input; an overflow is now a failing test, not only a boot
line.

**[[inv-i33]]** — the boot root seeds its own name at birth, which is the one
place in the tree where a Spoor's recorded path is a root rather than an
accumulation.

## Error paths

Returning nothing and continuing: an absent or malformed archive (the filesystem
is simply empty); an archive with more entries than the table holds (the load
truncates — and **says so**); an entry the load cannot place (skipped, counted
and reported); a random pull that finds no device, fails to negotiate, cannot
allocate, times out, or returns only zeroes. The last three are also failures
of `devramfs.load_complete` on the boot archive.

Returning failure to the caller: a walk step from a file; a byte read of any of
the three directories, or of an archive directory; a
write to the read-only boot filesystem; an environment operation naming an id
that no longer exists; a create anywhere but the environment root; a spawn
environment block that is unterminated, malformed or over a ceiling; a random read
before the source is ready; a first directory entry too large for the caller's
buffer, which must be an error rather than zero because zero already means
end-of-directory.

Ending the world: an environment freed twice.

## Performance

The archive is parsed once at boot. Environment lookups are linear over 64 slots
and enumeration is linear per step, so a full listing is quadratic in a bounded
64 — irrelevant at this size, and worth knowing before anyone raises the bound.
Random reads are a buffer copy, with a re-key every 984 bytes and a device
round-trip every megabyte.

## Prosecution

- **The random buffer's first fill is not secret, and only boot ordering hides
  that** (below). Any new consumer of randomness placed earlier in boot would
  serve a constant. This is the property to re-establish whenever boot order
  moves.
- The readiness gate must keep counting *only* unobserved sources. Admitting the
  bootloader seed would make a key derivable in part from a published address.
- The all-zero rejection must stay. It is the only thing standing between an
  incoherent transfer and a source that believes it is seeded.
- Both bounds on the device poll must stay. Removing the real-time one
  re-introduces a failure that depends on host speed; removing the iteration one
  lets a stopped clock hang the machine.
- The environment's ids must stay monotonic and never reused, and the minted
  device number must stay stamped at walk time — the identity it prevents
  colliding is consumed by a cache in another subsystem that has no way to
  detect the collision itself.
- An open variable's reference on its environment is owned exactly while the
  Spoor is open. A path that set the open flag without this Dev's open or
  create would drop a reference it never took; one that freed an open Spoor
  without its close hook (`spoor_unref`) would keep an environment alive
  forever.
- The environment's flat-block render must keep **skipping** entries it cannot
  encode rather than emitting them (below).
- The ramfs table's pointers into the archive mean the archive can never be
  freed; anything that frees it must first copy the names and data out.
- The ramfs load must keep placing an entry only under a directory already
  placed, and keep counting every entry it refuses. A load that invented a
  missing parent would hide a packer that dropped one; a load that dropped an
  entry silently is the failure B-1d found.
- A walk from a file must keep failing, `..` included, and `..` must keep
  climbing one level — the flat table's "`..` is the root" survives only as the
  root's own `..`.
- The chain that keeps the loader on the device fails closed at three places:
  `mkcpio.py --require` deletes an archive that lacks `lib/libc.so`,
  `lib/libdlprobe.so` or the prover when the sysroot built `libc.so`;
  `devramfs.live_lib_when_prover_ships` fails the suite when the prover ships
  without its loader; and joey fails the boot on the same condition, before and
  after the pivot ([[sub-stratum-boot]]).
- Directory cursors must stay strictly increasing and never zero.

## Seams

The boot archive is still never freed. Environment sharing across a fork is
reserved but not built — a child gets a copy, unless its spawner names a
different environment in the spawn record's tail, and then exactly that. The environment is one
level; the ramfs has been a tree since B-1d. Symlinks in the archive are still
refused (`mkcpio.py` never emits one: a link to a file packs the file's bytes, a
link to a directory is skipped).

## Caveats

- **The random buffer's first fill is a compile-time constant.** A re-key
  generates its buffer *from the cipher's current state*, and on the first call
  that state is the zeroed one it was born with — a public value. The seed is
  mixed only into the first 40 bytes, which become the new key and are then
  erased; the remaining 984, which are the ones marked available to serve, are
  the unkeyed keystream and are identical on every boot of every machine. What
  prevents them reaching anyone is that a second re-key always runs before the
  first consumer — and that second re-key happens unconditionally, whether or not
  the strong pull succeeded. **The exposure is inverted from what one would
  expect**: on hardware *without* a CPU generator the readiness gate is still
  closed in that window, so reads fail safely, while on hardware *with* one the
  gate is open and a read in that window would return the constant. Verified: the
  first re-key runs from the zeroed state; the seed reaches only the first 40
  bytes; the servable window is the remaining 984; the second re-key is
  unconditional and precedes every consumer. Not verified as reachable — no
  consumer exists in that window today, which is why this is a structural note
  and not a live defect. No test can see it: every random test runs after boot,
  by which time the buffer is secret.
- **Two documents state that seeking to the end of an environment file works,
  and it does not.** Whether positioned reads and seeks are permitted is a
  separate, explicit flag on each Dev, introduced precisely because an earlier
  version inferred it from the presence of a metadata handler and got it wrong.
  The environment Dev added the metadata handler and did not set the flag, so the
  seek is refused before it ever reaches the size lookup. The guard did exactly
  its job — and the code comment and the reference document both record the
  belief the guard exists to falsify, which makes the error look corroborated.
  Verified: the flag is absent; the refusal precedes the size lookup; both
  documents claim otherwise. The underlying operations do honour offsets
  correctly, so the flag appears simply to have been forgotten.
- **A stale restatement of the same constant, twice, in two places.** The ramfs
  table cap was raised from 32 to 64 to 128 to 256 over the project's life; the
  comment block explaining the raises is meticulous, and a second comment thirty
  lines below still stated the previous value. The reference document states the
  *original* value, and contradicts itself on the test count in two different
  sections. **The comment that gets corrected is the one the change was about;
  its restatement elsewhere is not** — the same failure in prose and in code, for
  the same reason. At B-1d (cap 1024) the second comment was rewritten to name
  the constant instead of restating its value.
- **A defensive fallback whose justification had expired is gone.** The ramfs
  supplied a default file mode when the archive's was absent, justified by the
  claim that the archive generator always emits one fixed mode, which stopped
  being true when it began preserving each source's permissions. Since B-1d the
  load keeps only a regular file or a directory, so an entry with no type bits is
  refused and counted, and the fallback was removed.
- **A refused environment id answers EIO.** A walked variable used from a
  process with another environment fails clean, but the open and the stat report
  the generic I/O error, which reads as a device fault. The precise answer is a
  stale handle (`ESTALE`), which the registry does not carry yet.
- **The flat environment block skips what it cannot encode, and this is the right
  trade.** Rendering the environment in the conventional flat form cannot express
  a name containing an equals sign or a value containing a zero byte, because
  those are the format's own separators — and emitting them raw would not
  truncate the answer but *corrupt* it, splitting one variable across two or
  folding one into another's value. Absence is a state every consumer already
  handles; a wrong value it cannot distrust is not. Notably, the same render goes
  to considerable trouble to be offset-aware precisely so it never drops a
  variable silently — so it accepts, for the unencodable case, exactly the
  failure mode it built machinery to avoid, because there the alternative is
  worse.
- **A comment promises a loud failure that would not occur.** The environment Dev
  documents its choice not to enforce permissions by asserting that enabling them
  would fail every open. It would not: the permission path consults the metadata
  handler, which reports the *calling* process as owner, so every check would
  pass and the change would be silently inert. The decision is right; the stated
  guard rail does not exist, and a comment promising noise where the reality is
  silence discourages the test that would reveal it.
- **The boot filesystem reports its truncation; the hardware enumeration next
  door does not** ([[sub-kernel-discovery]]). The difference is history: this
  one's comments record the cap silently truncating twice, once dropping files
  the boot expected. It learned because it was bitten — and since B-1d a
  truncation or a skipped entry fails `devramfs.load_complete`, because a boot
  line nobody asserts on is a report nobody reads.

## Provenance

Read from `kernel/devramfs.c` (662), `kernel/env.c` (452), `kernel/devenv.c`
(376), `kernel/random.c` (654), `kernel/chacha20.c` (102) and the three headers,
2026-08-02, at `631c8ade`. Cross-checked: the boot ordering of device
initialization against the strong re-seed, every caller of the random API, the
seek and positioned-read gates, the metadata stamp, the permission path's choice
of vtable slot, the device-registration consistency check, the archive
generator's mode handling, and the 40 registered tests across the five files.

[[chg-2026-08-16-seven-small-surfaces]] records this interval.
[[chg-2026-09-06-content-mayexec-vouch]] adds the #217 `may_back_exec` vouch.
[[chg-2026-09-06-fs-permission-absorb]] makes devramfs's `perm_enforced = true` +
the `PRINCIPAL_SYSTEM`/`GID_SYSTEM` `stat_native` stamp explicit (absorbed from
docs/reference/99): the boot FS is the one enforced backing, and boot survives it
because the traverser owns everything it touches.
[[dec-2026-09-25-devramfs-directories]] (B-1d, 2026-09-25) makes the ramfs a
tree: the table gains a leaf and a parent, the load its refusals, walk its
per-directory lookup and climbing `..`, readdir its per-directory listing, and
the suite seven tests (five over crafted archives, the boot archive's
completeness, and the live `lib/`).
