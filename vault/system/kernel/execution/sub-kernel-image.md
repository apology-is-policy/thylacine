---
id: sub-kernel-image
type: sub
parent: moc-kernel-execution
title: "The Image cache — one copy of a binary's text, and a proof that eviction cannot race a mapper"
code: [kernel/image.c, kernel/include/thylacine/image.h, kernel/test/test_image.c]
audit: hard
guarded-by: [inv-i36, inv-i7, inv-i32]
validated-by: [prose, gate-smp]
locks: []
hazards: []
abis: []
design: ["docs/EXEC-LOAD-DESIGN.md"]
created: 2026-08-03
updated: 2026-12-30
---
## Purpose

Two Procs running the same binary should fault into the same physical text
pages. This is the registry that makes that true: a fixed table keyed on a
file's identity, holding one reference to a file-backed Burrow per cached
segment. The first exec creates; the second finds.

Since DISTRO D-3 the same registry also backs the phenotype file-backed `mmap`
arm, so a shared library mapped read-only into many Linux-phenotype Procs dedups
exactly as a shared `a.out`'s text does — the consumer generalised from exec to
any read-only file-backed map.

The heritage name is kept deliberately — this is the Plan 9 Image, rebuilt on
the dual-refcount Burrow lifecycle.

## Contract

Two production entry points since the round-2 close of B-1a' (2026-09-23):
the lookup, whose ownership rule is the whole of its contract, and
`image_cache_reclaim(want)`, the user pool's reclaim step (below).

**`image_lookup_or_create` always consumes the caller's Spoor on success** —
adopted into a new Burrow on a miss, clunked as redundant on a hit — and returns
a Burrow carrying one handle reference the caller owns. On a NULL return it
consumed nothing.

That asymmetry is the part a caller gets wrong. The function reads like a
lookup and behaves like a transfer.

**A conversation has no Image** (2026-12-26, S29-550). For a Spoor whose qid carries
`QTPOLL` (a terminal, a socket's data, a readiness file) the answer is NULL. Every file
Burrow is made here, so no page fault ever reads one: such a read takes a message or waits
for the keyboard, and goes deeper into the kernel stack than a page-in may. The callers
refuse it first and say why ([[sub-kernel-syscall-dispatch]]); a file's type is written
when it is walked to, opened or created, so none becomes one under its mapping.

**Only versioned content is cached (operator vote 114, round 31 F1).** Before
the search, the lookup asks the Spoor's Dev `content_versioned`. A file that
answers no -- every file of a dev9p session not latched cacheable, netd's
among them, and a dev9p open that can stage (vote M29: its reads overlay
bytes the server may yet refuse) -- is created un-registered, as a bypass is: its Burrow holds the
Spoor exactly as long as a mapping does and never answers a hit, so whatever
the server keeps for that open (a connection slot) goes with the last
mapping, no later mapper is served its bytes, and none inherits its size.
A private image is never registered, so it never answers a hit whatever the
order; asking before the search also keeps an unversioned open from taking a
versioned entry's Burrow (round 32 F4 corrected the reason given here).

**A private image's pages are its payer's (operator vote 118, 2026-11-13).**
`image_lookup_or_create` takes the address space the caller is about to map
the image into and its I-32 verdict (`payer`, `payer_exempt`). The private arm
hands both to `burrow_payer_set` before the Burrow is returned, so the
image is born with a payer: the mapping cores pass the mapper's space, exec the
space it is building. So does the BYPASS arm (audit round 34 F2): an image the
full cache cannot register is never served to another mapper and never
idle-reclaimable, a private image in all but how it got there. A cached image ignores both; its pages stay the system
cache's, shared and idle-reclaimable (below). A NULL payer is legal and leaves
the record lapsed, so the first faulter that mints pays; the unit tests that
never fault pass it. The record, the mint charge and the refund are
[[sub-kernel-burrow]]'s; the fills that charge are [[sub-kernel-fault]]'s.

The key is seven fields: device class, device number, qid path, **qid version**,
file offset, page-rounded size, and executability. Three of those carry
arguments worth stating.

**The device number is the whole 64-bit devno.** Two instances of one Dev reuse
qids freely; the device number is what tells their files apart. The minter never
wraps and never reuses a number ([[sub-kernel-spoor]]), and a `_Static_assert`
pins the entry's copy to the Spoor field's width, because a narrower copy would
read instances 2^32 mints apart as one file and serve one the other's cached
pages. `image.devno_full_width_distinct_entry` holds them apart, with the same
wide devno hitting its own entry as the control.

**The qid version is what makes coherence free.** A binary replaced atomically
gets a new version, so it is a different key and misses the old entry; a Proc
that already exec'd stays pinned to the bytes it started with. No invalidation
path exists because none is needed.

**A file mapping keys on the version its size probe fetched**, not the one its
descriptor was opened at: `image_lookup_or_create_at(..., key_vers)`, which the
`mmap` arms call with `spoor_file_size_vers`'s answer; `image_lookup_or_create`
keys on the Spoor's own version, which is current for exec's fresh open. A
write on the same client after an open moves the file's version on, and keyed
on the open-time version a later mapping would find the Image from before the
write (LARDER-DESIGN 12.6; M15 round 5, R5b-F8).
`image.mapping_keys_on_the_probe_version` holds it: keyed on the descriptor's
version the lookup misses the probe-keyed Image, keyed on the probe's it hits
(the control).

**Executability is in the key because of a fault-arm coupling.** A crafted ELF
can declare two `PT_LOAD`s over an identical file window with different X bits.
Without that field they would share one Burrow mapped at two protections, and
the fault handler's I-cache sync is gated on whether the fill is executable — so
a non-executable fill could leave an executable mapping of the same pages
unsynced. Each Burrow takes the key's executability as its **exec class**
(`file_exec`): the fault handler syncs every fill of an exec-class Burrow,
whichever mapping faulted, and `vma_args_ok` refuses an executable mapping of
any other. The class, not the key alone, is what holds: a protect can cut an
RX mapping of one Burrow down to R, so a dual-protection Burrow IS
constructible, and a fill through the R piece is executed by the RX piece
(audit round 32 F2; the key once claimed to make it unconstructible). A
legitimate binary never notices: the same segment always carries the same bit.

## Mechanism

Three phases, and the middle one is outside the lock.

**Search** under the cache lock. On a hit: take the caller's reference, stamp
the LRU clock, drop the lock, and clunk the redundant Spoor *outside* — because
closing a Spoor can sleep.

**Create** with the lock released, because building a file-backed Burrow can
sleep too. This opens a window in which a second Proc can register the same
image.

**Re-search and install.** If the window was lost, the loser takes a reference
on the winner and unrefs its own surplus Burrow, which frees it and clunks the
Spoor it adopted. If the table is full of live images, the fresh Burrow is
returned **unregistered** — it lives on its mapping and is simply not shared.
Degrading rather than failing is the right call: an exec must not fail because a
cache is full.

The refcount claim across all three outcomes is *one clunk per Spoor*, and the
file states it as an invariant and then walks each path against it. That is the
correct shape for a rule that is easy to satisfy twice.

**The backing-size stamp (#194).** `image_lookup_or_create` takes the
caller-sampled backing file size and stamps it on the fresh Burrow (`file_limit`)
before publication — the Burrow is private at that point, so no lock is needed.
The fault arm reads it to refuse a page wholly past `round_up(file_limit)` with
SIGBUS, closing the lying-ELF mint: a phdr claiming `filesz` beyond the real file
end used to demand-zero the difference against the uncharged FILE posture. The
failure policy is the caller's, and the two consumers differ — the guest-facing
`mmap` arm fail-closes on an unknown or hostile-near-2^64 size (`-EIO`) before
mapping, while exec passes `spoor_file_size` and tolerates
`BURROW_FILE_LIMIT_UNKNOWN`, sound only because the sole size-less backing Dev is
the baked, immutable ramfs where a lying ELF cannot be authored. On a cache HIT
the entry keeps its creation-time limit and the caller's value is ignored: one
sample per cached image, the close-to-open shape.

## Data structures

`struct image_entry` — the seven key scalars, the Burrow holding the cache's
single reference, and an LRU stamp. The table is BSS, so zero means empty and
there is no initialization allocation; `image_cache_init` only flips a flag and
extincts if called twice.

The key is sampled into the entry at install rather than read back through the
Spoor, which matters: the Burrow outlives any particular caller's handle on that
file, so the cache must not depend on being able to re-read it.

## Concurrency

One global lock, plain rather than IRQ-saving, justified by every entry being
process context: exec, the phenotype `mmap` arm, and since the round-2 close
the pool's reclaim, which runs in the allocating context -- a fault, under that
space's `as->lock`, or an attach, whose block is allocated under no lock since
2026-12-25 ([[sub-kernel-burrow]]).

**Lock order is [`as->lock` →] cache lock → Burrow lock → the buddy**, never
the reverse -- the reclaim adds the two ends: it may be entered with an
address space's lock held and it frees pages under the Burrow lock's shadow
(outside it, leaf order) -- and the reason it
can never be the reverse is structural: the free path never re-enters the cache,
because an entry is always detached from the table *before* the reference that
frees it is dropped.

**The eviction-safety proof is the best argument in this area**, and its shape is
worth naming. The question "could a concurrent mapper be part-way through
claiming this entry?" is a race question, and racing questions are usually
answered with more locking. Here it is answered by *reachability*: to take a
reference or add a mapping, a Proc must first come through
`image_lookup_or_create`, which takes this lock. So while eviction holds it, no
such Proc exists — and an entry showing exactly one handle reference and no
mappings therefore has no in-flight claimant, cannot gain one, and once detached
is reachable by nobody. The final unref happens outside the lock and still cannot
race.

That converts an SMP timing argument into a static claim about who can reach
what. It is the same move the MMU makes when it pre-demotes the allocator zone
at boot to make a block-split race unreachable rather than guarded — and it is
the strongest form of this kind of reasoning in the tree.

One subtlety worth flagging for a future editor: the victim scan does not test
`used`, relying on the free-slot scan above it having returned early if any slot
were free. Correct, and stated in prose at the function level, but the two loops
are coupled by an argument rather than by a check.

## Invariants enforced

[[inv-i36]] — condition 1 (the pinned version *is* the key), part of 3 (the
cached Burrow is read-only over a kernel-pinned Spoor), and 7's sharing clause:
shared text is charged once because the dual refcount means one set of pages.
Since #194 the `file_limit` stamp keeps that posture honest: a page wholly past
the backing file's end faults to SIGBUS rather than minting an uncharged
demand-zero page, so the uncharged FILE charge is justified by real, shared file
bytes — the condition that always justified it.

[[inv-i7]] — the cache is a handle-count holder. Its reference is what keeps
text resident after the last Proc unmaps, which is the temporal half of the
Plan 9 design: exit and re-exec finds the pages still there -- and, since the
round-2 close, finds the ENTRY still there even when pressure has taken the
pages: the Image outlives its pages, as Plan 9's does.

[[inv-i32]] — the cache is the pool's reserve under pressure and its pages are
charged to their holders (the round-2 audit's F8, below): a cached file's pages
are pool memory, a mapping of them is the mapping space's charge, and an idle
image gives its pages back before a user allocation is refused.

## Error paths

A bad-magic Spoor extincts — it means a use-after-free reached here, and
continuing would corrupt a cross-Proc structure. Zero length or an overflowing
length returns NULL *without* consuming the Spoor, matching the Burrow
constructor's convention. Allocation failure returns NULL the same way. A full
table of live entries is not an error at all.

## Performance

Linear scans over a fixed 128-entry table, twice per miss. Trivial against the
page-ins it saves. The cap is sized at two entries per binary since rodata
joined text — roughly sixty-four binaries. Since D-3 the same table also holds
phenotype library maps, so under a Linux workload the 128 slots are shared
between exec text and mmap'd `.so` text and the effective binary count is lower.

## Prosecution

On any change: that every path still clunks the Spoor exactly once — miss adopts,
hit clunks, race-loser frees-and-clunks; that the create stays outside the lock
*and* the re-search stays after it, since dropping either turns the create race
into a double registration; that eviction still selects only on
`handle_count == 1 && mapping_count == 0`, both read in one hold of the Burrow's lock, and still detaches under the lock
before unreffing outside it; that the executability field stays in the key, in
both search passes and the install; and that the lock order to the Burrow lock
stays one-directional.

## Seams

- **Reclaim is per page since round 3, but still under the cache lock.** A
  pick strips only the pages still wanted (B-1a' audit F14: a 256 MiB idle
  image no longer costs one refused allocation 65536 takes), under
  `g_image_lock` and the allocator's `as->lock`; an LRU within an image
  (rather than lowest slot first) is a later refinement, not a hole.
- **Bypass is invisible.** A cache full of live images silently stops sharing.
  There is a counter, and nothing reads it.
- **No `/ctl` surface** for the four diagnostic counters, which are maintained
  and only reachable from tests.

## Caveats

**The header says there is no production caller.** Its closing paragraph reads
*"At R-3 there is NO production caller: exec still slurps (R-4 wires
`image_lookup_or_create` in place of the eager whole-ELF read)"* — naming the
exact sub-chunk that would land the consumer. That sub-chunk landed;
[[sub-kernel-exec]] calls it, and `main` calls the initializer. A reader who
trusts the paragraph concludes this file is dead code. Task #64. Since DISTRO
D-3 there are two production consumers, not one: exec and the phenotype
file-backed `mmap` arm in the syscall layer both call `image_lookup_or_create`.

**Content-keyed deduplication is refused permanently.** Sharing here is by file
identity only. The cross-binary content scan that would be KSM is declined as an
ASLR-defeating side channel — a decision, not a gap, and the header is careful
to say so.

## The cache holds 9P sessions' fids (FT-3a3, 2026-12-15; ARCH 21.12 part 7)

A registered Burrow holds its Spoor by a keep, not a reference (`burrow_keep_spoor`, called after
`g_image_lock` is dropped, the caller's handle reference keeping the entry from eviction meanwhile;
[[sub-kernel-spoor]]). So the Dev hears when nothing but entries holds the file: for dev9p its fids
become the kernel's and stop counting against the Proc that opened it. A mapped file whose descriptor
is still open stays that Proc's (vote M110, 2026-12-21; until then the install handed it over at
once, and a program that mapped a file and kept it open held a fid nobody was charged for, as many
as it had descriptors and maps). Exec holds nothing but the image, so its file is handed over at the
install. A hit hands nothing over, and a Burrow the cache did not register (private, a bypass, a lost
race) holds a plain reference, so at most 128 opens, each with its base directory, are ever held
uncharged.

An entry marks its Burrow (`burrow.cached`), and `entry_leave` takes the mark off under the same lock before the
cache's reference is dropped. A free that finds the mark is a drop too many by someone else, and it stops the
machine there. Without it the entry named freed memory, and the first thing to go wrong was whatever that memory
became: a test that dropped one image twice was seen 490 tests later (2026-12-25).

`image_cache_reclaim_dev(dc, devno)` evicts every idle entry of one device, a few at a time (victims
detached under the lock and freed outside it, as the install's eviction does); a 9P walk at its limit
uses it to give back the fids of its session's idle images. It answers how many files that closed: an
entry whose file a descriptor or another window still holds goes too, and counts for nothing.
In a system call it offers the CPU between two images (`sched_loop_offer`): 128 of them can go in one
call, and one of fewer than 256 pages does not offer it itself (`long_loops.images_let_go`). An unmap or
an exit lets each image go in a call of its own, and the offer between them is `burrow_free_deferred`'s
(`long_loops.images_let_go_one_by_one`).
Witnesses: `image.handover_when_only_the_cache_is_left`, `image.reclaim_counts_what_it_closes`,
`image.reclaim_dev_takes_only_its_idle`, `image.bypass_takes_a_payer`,
`dev9p.image_keeps_charge_while_open`.

**A session is not kept alive for its images (2026-12-25).** An entry holds its file, and the file
its 9P session. A program that was run from a mount therefore kept the session of the mount open
long after the last unmount, until 128 other images had pushed the entry out: at a logout login waited
for the home's server, which waited for its client. The same call is now made when the last holder of a
session goes that is not such an entry ([[sub-kernel-ninep-attach]] counts them). An image that is still
mapped then stays, for its pages are in use, and the drop of its last mapping asks again
([[sub-kernel-burrow]], `Dev.unheld`). Nobody loses a hit by it: without a holder no lookup can
come with the session's number. Witnesses: `p9_closer.unheld_session_ends_at_a_close`,
`_at_a_hand_over`, `_at_an_unmap`, `_at_a_long_unmap`, `_at_a_handle`, `_behind_a_closer`; on a guest `ls-logout`;
on the host, with random calls inside each other, `tools/test-burrow-files.py`.

**A file that lost its name is not kept for its images (2026-12-28).** A server keeps the bytes of a removed
file while somebody has it open, and an entry has. A program that had run and was removed, or that a new build
was renamed over, so kept its room on the disk until 128 other images had pushed it out: a loop of build, run and
`rm` filled the pool with files that nobody could see. `dev9p_unlink` and `dev9p_rename` now call
`image_cache_name_gone(dc, devno, qid_path)` for the file that lost the name ([[sub-kernel-ninep-dev9p]]). One loop
serves this call and the one before (`idle_leave`). The idle images of the file leave at once. One in use is marked
(`burrow_lose_name`: `Burrow.unnamed`, never cleared), and the drop that leaves the cache's own reference as the
only one lets the marked idle images of the device go (`image_cache_reclaim_unnamed`). It goes by the mark and not by
the file's number. Stratum gives a number to another file once nobody has the old one open there, and of an image
that was made through a cached open ([[sub-kernel-ninep-dev9p]]) it knows nothing: that image can be in use while its
number is the next file's. The mark is set and the counts are read in one hold of the Burrow's lock, and a
drop counts down and reads the mark in one hold too, so whichever of the two comes second sees the other.
An image in use stays an entry until then. Out of the table its pages would be charged to nobody, and 128 would
bound nothing (vote 118: a cached image's pages are the cache's). A program started again from another name of the
same file (a hard link) makes a new image, which has no mark; all it lost is a cached text.
A caller that is killed in the call takes no answer, and the server may have done what it asked: the images go then too,
and at worst a cached text was lost for nothing.
Not covered, and then the entry leaves by its turn as before:

- a victim whose name the Larder does not know, so that no `qid_path` is at hand. After a killed change it knows no
  name of the session until each is looked up again;
- a victim that is another file than the Larder said: the name is looked up before the request, and another thread's
  rename over it can reach the server in between;
- a program whose file was opened before the removal and registered after it;
- a removal that another client of the server made, and one through a Loom, whose child operations do not pass
  dev9p's slots ([[seam-larder-loom-bypass]]).

Witnesses: `image.a_lost_name_lets_the_file_go`, `.a_lost_name_and_another`, `.a_lost_names_number_is_anothers`,
`.a_lost_name_takes_every_window` (they leave eight at a time), `.a_lost_name_meets_the_last_drop` (the three orders in
which a mark and a last drop can meet, made with `burrow_hold_hook_for_test`), `dev9p.a_removed_files_image_goes`,
`.a_removed_programs_last_mapping`, `.a_killed_removal_lets_the_image_go`; on the host, with random calls inside
each other and between a drop and what follows from it, `tools/test-burrow-files.py`: under ASan it also sees a Burrow
read after its lock was let go. In a guest (2026-12-28), a program of 200 MB run and removed twenty times on a pool of
2.4 GB: with the kernel before this the pool was full in round 11.

## The cache is the pool's reserve under pressure (2026-09-23; B-1a' audit F8)

The round-2 audit of B-1a' prosecuted the cache against the physical user pool
([[sub-kernel-mm-phys]]): a FILE page-in takes a pool page and installs it
against no address space, so a toucher's text pages counted against no cap
(a confined Proc never saw its own text), and when the toucher died its
images stayed -- handle 1 (the cache's), mapping 0, pool-charged -- evicted
only when 120 more distinct images pushed them out of the 128-slot table.
128 slots by 256 MiB of `sys_mmap_file` windows is 32 GiB of admissible
hoard; with the pool physical, "eat all RAM" had become "hold the whole pool
after death, while free-able memory exists", every later user allocation
refused. Plan 9 answers it with `imagereclaim()` when the page pool runs low;
Linux with page-cache reclaim under pressure and memcg charging the page cache
to the toucher. Both halves are built.

**The reclaim.** `image_cache_init` registers `image_cache_reclaim` with the
allocator (`capacity_set_reclaim`); `alloc_user_pages` calls it with the pages
it needs whenever `pool_charge` refuses a NON-exempt charge, and asks the pool
again if it freed anything. Under `g_image_lock` the function picks, repeatedly,
an image that is leaving the cache (below), and when none of these holds a page
the least recently used IDLE entry that still holds pages -- `handle_count ==
1`, `mapping_count == 0`, `burrow_image_resident_count > 0` -- and strips it
(`burrow_image_strip(b, want - taken, &leaving)`, [[sub-kernel-burrow]]: resident
pages taken out of the map lowest slot first, the nodes they empty
too, no COW put since FILE never shares, stopping at the pages still wanted
-- round 3's F14), until `want` pages are taken, or 256 (`IMAGE_STEP`, one piece of
a wipe; who wants more asks again), or no idle image holds a
page. They are freed behind the lock, for each is wiped as it is freed and every start of a
program needs the lock ([[sub-kernel-mm-phys]]; until 2026-12-29 up to 512 were freed under it); an image stripped in part stays the least recently used and yields the
rest on the next pick. The entry STAYS cached, empty once every page has
gone: the next lookup hits it and its next fault pages the same bytes in
again from the pinned Spoor -- the Image outlives its pages.
Diagnostics: `g_image_reclaims` (calls that freed a page) and
`g_image_reclaimed_pages`. The pages it could take are in the pool's `spare` count, which the Burrow keeps
as its last user goes and a new one comes ([[sub-kernel-burrow]]), so nobody is told of a shortage on
their account. `image_cache_idle_pages_for_test` adds them up by walking the cache.

**An image that leaves gives its pages back first** (2026-12-30, review OOOO). An idle image leaves the table when its
session ends, its file loses a name or another image needs its place. Its pages are spare, as room that a program can
have, until each is free, and to free them takes as long as wiping them does. In the first form the image was out of
the table and dropped whole: a program that asked for memory meanwhile found nothing in any cache and was refused,
while the pool said that it had that much room. Now `entry_leave` puts the image on `g_image_leaving`, where the
reclaim finds it like an entry (and before the entries, for nobody will map it again), and whoever took it out empties
it with `leaver_empty`: at most 256 pages in one hold of the lock, each round a step that a reclaim which finds nothing
waits for ([[sub-kernel-mm-phys]]), the CPU offered between two. The image is off the list and has no page left when
its reference is dropped; `burrow_free_internal` stops the machine at one that has. Lookups do not see the list, so
what a session's end or a lost name means has not changed.
Witnesses: `long_loops.an_image_is_wiped` (a thread beside asks for all that counts as spare in the middle of it, and
has it), `image.what_makes_room_goes_in_a_step`, and `tools/test-burrow-files.py`, where somebody asks wherever the CPU
is offered; six of its planted faults.

`b->cached` says that the cache holds a reference: from the entry until the image is empty, on `g_image_leaving` too, for
its pages count as spare that long. The tests' release of an entry in use (`image_cache_test_release`) takes the mark
away in one hold of `v->lock` with the count (`burrow_uncached_for_test`): between the two a last user could go, and the
Burrow would leave with spare pages, which stops the machine.

**Why the strip is safe is the eviction proof, reused.** Idle is stable under
`g_image_lock`: to take a reference or add a mapping a Proc must first come
through `image_lookup_or_create`, which takes this lock, so an entry showing
exactly one handle reference and no mappings has no in-flight claimant and
cannot gain one while the lock is held. Two references come without the lock. The
last unmap of an image whose file lost a name, or whose session nobody else holds, keeps a handle until it
holds no lock ([[sub-kernel-burrow]]), and a fault pins the image over its read, while a
sibling may unmap it ([[sub-kernel-fault]]). Both counts are read in one hold of the Burrow's own
lock (`burrow_idle`, 2026-12-28), so either image is {2,0}, in use, and stays. Until then they were
read one after the other, and {2,0} could be read as {1,0}: no page was at risk, but the entry's
reference was then not the last, a drop of a marked image asked the cache from inside the cache's own
loop, and the stack that this takes was not in the gate's count. Two more facts make the pages
themselves unreachable: no PTE names them, because every mapping teardown
clears its leaves (and invalidates) before it releases the mapping reference,
and a dead space's stale translations cannot go live under its retired ASID;
and a fault whose mapping went while it read (`file_demand_page_slow`) looks for it
again under `as->lock` before it installs anything, and finds none. What the reclaim may hold
when it runs -- the allocator's caller's `as->lock` -- sits ABOVE the cache
lock in the order; nothing takes the cache lock or a Burrow lock and then
allocates a user page (the lookup creates outside the lock; the pagemap
allocates its nodes outside `v->lock`), so the hook cannot deadlock against
its own callers. An exempt charge never refuses, so the TCB never reclaims.

**The holder charge.** Each FILE leaf a fault installs is charged to the
mapping space (`addrspace_charge_file`: `page_count` + a `file_pages`
telemetry; [[sub-kernel-fault]], [[sub-kernel-addrspace]]) and refunded per
leaf a range clear removes (`vma_uninstall_range_in`, [[sub-kernel-vma]]);
`/proc/<pid>/status` prints `file:` beside `tables:` ([[sub-kernel-devproc]]).
The page is the cache's, the mapping is the holder's -- the Linux RSS reading,
and the same shape this tree already used for a COW-shared page.

Witnesses: `demand_page.idle_image_reclaimed_under_pressure` (an idle image
with two resident pages; the pool parked full; one user allocation served by
one reclaim that freed exactly those two; the image empty and still the one
the next lookup returns) and `demand_page.file_pages_charge_the_holder`.

## Provenance

[[arc-revenant]] R-3 built the cache with no consumer; R-4 wired exec into it.
#45 widened it from text to every non-writable segment and doubled the cap; that
same change's audit added the executability field to the key. DISTRO D-3c
generalised the cache to the phenotype file-backed `mmap` arm and added the
`file_limit` stamp (#194), re-justifying the uncharged-FILE posture by real,
shared file bytes. The B-1a' round-2 close (2026-09-23) made the cache the
pool's reserve under pressure and charged its pages to their holders
([[chg-2026-09-23-b1a-prime-close-r2]]).

## Tests

`image.*` drives it in isolation with synthetic Spoors: hit and miss, distinct
files, the version discriminator, distinct offsets within one file, the
executability split, table exhaustion, and the zero-length reject.
`image.private_unless_versioned` holds two mappings of one identity off an
unversioned Dev apart, each clunking its Spoor at its last unref and keeping
its own size, with the versioned fake caching the same identity as the
control. The idle-evict
helper exists both for test isolation and as a real regression on the
detach-under-lock / unref-outside lifetime. That eviction can only take an
idle entry, so every `image.*` test that takes a ref reads its values first,
drops its refs, and asserts last: an assertion returns from the test, and a
ref stranded by a failing one is a live entry no later eviction can take,
which turns every later cache count red.
`demand_page.idle_image_reclaimed_under_pressure` drives the reclaim end to
end (the pool parked full; one allocation; the image stripped and still
cached; the next lookup a hit) and `demand_page.file_pages_charge_the_holder`
the holder charge.

## Referenced by

[[moc-kernel-execution]] · [[inv-i36]] · [[inv-i7]] · [[inv-i32]] ·
[[sub-kernel-exec]] · [[sub-kernel-fault]] · [[sub-kernel-burrow]] ·
[[sub-kernel-mm-phys]]
