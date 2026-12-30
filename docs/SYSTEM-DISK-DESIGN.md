# The system's files on a disk of their own

Status: sections 2 to 6 are built, section 7 is being built. Voted by the operator on 2026-12-25 (M143): from the Mac app's beta on, the
system's files are on a read-only disk of their own, joey binds them into the person's tree with the host owner's own
file first, and Stratum opens every pool format that was given out. What this document adds to the vote is marked as the
author's, and section 9 has what is left for the operator.

## 1. Why

One pool holds everything today: the Go tree, the manual, Halcyon's themes, and the person's home. A newer system comes
as a newer pool, and a pool cannot be merged with another. So a person who takes the next version of the Mac app gets a
second, empty system beside the first (vote M142), which will do for a test version and not for one that people live in.

With the system's files apart, an update changes the files that are the system's and leaves the pool that is the
person's. That pool then has nothing in it that a build made, except the directories that something is mounted on.

## 2. Two pools of one bake

`tools/build.sh` makes `fixtures/system.img` and `fixtures/pool.img`, each a Stratum pool.

| Path | Where | Why |
|---|---|---|
| `/thylacine-version` | both | the system's says which build the disk is of (section 4), the pool's which one made the pool, and that it is a pool |
| `/goroot` | system | Go's tree and the tools beside it |
| `/lib`, but `/lib/aurora` and `/lib/pouch-links` | system | defaults: Halcyon, DOSBox, beacon, ndb |
| `/lib/aurora/config` | pool | aurora writes it at every change of the F10 menu, so it is state. A person's pool has none before that |
| `/manual`, `/deck` | system | |
| `/etc/ssl` | system | the CA bundle |
| `/var` | pool | corvus's files |
| test data, containers, `/clade`, `/go-cache`, `/lib/pouch-links` | pool | no image for people has them; programs of the tests write there |
| `/tmp` | pool | an empty directory, which a session puts its own over |

One function of the build says which disk a path belongs to, and every write goes through it. A path that it does not
know ends the build, as a name without a line in `tools/people-image.list` does.

**Each pool has a key of its own**, `/bin/system-disk.key` beside `/bin/system.key` in the ramfs. The system's files are
the same for everybody and so is their key, which is there because Stratum has no pool without one. The person's key can
then become their own (section 9, question 1) without a change to the system's disk.

**Every image is made so, the gate's too.** A boot path that only people have is one that no test goes through. The
harness gives each lane its own copy of `pool.img`, as now, and all lanes read one `system.img`.

## 3. A second stratumd

joey starts `stratumd /dev/virtio-blk/<slot> --listen /srv/system-fs --keyfile /bin/system-disk.key --read-only` beside
the first. Two processes and not two pools in one:

- a pool of the person's that wedges does not take the programs away;
- at the shutdown there is nothing to save on it, so the order of the shutdown stays as it is;
- stratumd serves one pool per process, and its commit loop, its cache and its control socket are built on that.

It costs a second cache and a second mount at the start. Both are to be measured before this lands (section 8).

A stratumd used to claim the whole virtio-mmio bank. It claims the one page that its disk's slot is in now, 8 slots of
the 32, and takes the slot from its path (Stratum, branch `disk-page`). Two daemons therefore need disks in different
pages. On QEMU's `virt` machine: `pool.img` in slot 31 as today, `system.img` in slot 8, and the tests' `disk.img` in slot 0,
so that the two test programs which take the lowest slot with a disk still get theirs.

`--read-only` reaches the mount and the block device. QEMU opens the file with `readonly=on` as well, so the guest cannot
write to it whatever runs there, and one file can serve several machines at a time.

## 4. Which disk, and whether it is the right one

Whoever makes the machine says the slots in two words on the kernel's command line, `thylacine.pool-disk=31` and
`thylacine.system-disk=8`, as it says `thylacine.display`. The pool's server used to take the highest slot that has a disk. When the pool is
missing that is the system's, so beside a system disk joey starts nothing without both words. joey reads it from `/hw/chosen/bootargs`. The other way was to ask each disk for its id, which takes a driver
for each of them first.

On a board both disks are partitions of one card, `thylacine.system-disk=card/2 thylacine.pool-disk=card/3`, and joey hands each server its
partition as an open file (docs/BOARD-STORAGE-DESIGN.md 3 and 4).

The ramfs has a file `/bin/system-disk.version` with the text of that disk's `/thylacine-version`: a sentence, the commit, and a number
drawn for that bake. joey compares the two before anything of the disk is bound. The three things of one version, kernel, ramfs and
system disk, belong together, and the app keeps them in one directory. A mismatch is a mistake of whoever made the machine, and it is said in one
line and ends the start:

    joey: the system's disk: it is of another build than this kernel's files FAILED

**The pool's text has one line more, "This is the pool of that build."** Each disk has a key of its own, so the two in each other's place do not
open. With the keys changed over as well they do, and until 2026-12-30 the pool had the very text of the disk that made it: it passed for the system's, and the
system's disk was then opened as a pool, to be written to. Now joey says this, and ends the start before the pool's server runs:

    joey: the system's disk: it is the pool, so the two disks may have each other's place FAILED

The line is joey's (`pool_says`). It writes it into a person's pool, and `tools/build.sh` reads it there for a developer's. A pool that was made before has no
such line, but its text is an older build's. Only a developer can have two alike still: a pair of disks from before that day, kept by
`THYLACINE_MKFS_PRESERVE=1`, or by a target that builds programs and the ramfs and no disk, until the next bake of both.

**The two keys have to differ.** The line says that a pool is no system disk. It cannot say that what is in the pool's place is no copy of the
system's disk, with that disk's key beside it, for the pool's server has written before anybody can read there. So joey compares the two keys before it starts
either server (`disk_keys_check`), and leaves nothing of them in its memory:

    joey: the system's disk: the pool has the same key, so it may be the same disk FAILED

What remains: the system's disk of **another** build in the pool's place, with that disk's own key as the pool's. The keys differ then, and the disk in the
system's place is the right one, so that other disk is written to and becomes the root. It takes two mistakes and is not this machine's system disk. A
rule that a pool has to have the line would end such a start; it cannot come while pools from before the line are in use.

The system's server is started first, and the pool's when the two texts have been compared: a server writes to its pool as soon as it
has it, and beside a wrong system disk the pool may be somebody else's.

A ramfs without that file has no system disk, and everything is in the pool, as today. That is how a Pi's image and an older
pool go on, and how this can land in steps.

## 5. The tree

The pool stays the root, as voted. After the pivot joey binds, in this order:

1. `/srv` and `/bin`, as today;
2. each top directory of the system's disk. `/lib`, `/etc`, `/manual` and `/deck` become unions with the pool's own, which is made where the pool has
   none: the pool's is first and takes the creates, the system's is behind it (7.6). Any other, which is `/goroot`, is mounted whole, unless the pool has files
   in its own; then the two are a union as well;
3. the rest of what it binds today: the initrd's `/lib` in front of the two, `/proc`, `/ctl`, `/dev`, `/hw`, `/env`.

A union of ours is one level deep (ARCHITECTURE 9): a pool that has `/lib/halcyon` would hide all of the system's
`/lib/halcyon`. So where both have a directory of one name, joey binds a union there too, and goes on below it. Below `/lib` and `/etc` it goes by the
SYSTEM's directories, and makes in the pool each one that the pool has none of, so that a file can go in front of any of the system's there: a dozen of them,
which `tools/test-joey-sysdisk.py` counts, with as many again to spare. Everywhere else it goes only where the POOL has directories, so the work is bounded by
what the host owner has put there and not by the system's tree.

The result is the vote's rule: the host owner's own `/lib/halcyon/session` is found before the system's, file by file, and taking it
away brings the system's back.

**Nobody can write to the system's disk, and a create in a union needs a member that takes it.** How a host owner adds a file of their own is section 7.6.

**What the pool has in the way stays in front, and the start goes on.** A file, a link or a FIFO with the name of a directory of the system's, a
directory that cannot be opened, too long a path (160 bytes), more than 47 below the top: each has one line, and the
system's is not seen there. Where the pool has nothing and can be given nothing (it is full, or there are 47 already), the system's is seen, and the line says that
no file can go in front of it. A directory that does not say what is in it, one that joey may look for no name in, or one that is too deep (8), goes in front of the
system's all the same, and its line says that a directory in it hides the system's of that name. The system's files are found there by name, also by
somebody whom the pool's directory keeps out; a list of the two is asked of the first, so `ls` is refused to them. No pool out of a bake has such a line, and the gates take one for a failure. To end the start for it would leave nobody a way to mend it from inside. What is wrong with the system's own disk
does end the start.

A directory that is in the pool only because an older system put it there would hide newer files. That is why the pool gets no
system file at all from the first beta on: there is no old copy to tell from one that somebody changed. The directories that joey makes there are
empty, and an empty one hides no file of the system's. It would hide a FILE of its own name, so a name that was a directory of the system's below `/lib` or `/etc`
does not become a file's in a later version.

## 6. What it means for authority

- **I-34, I-5**: a stratumd's right to the hardware shrinks from the bank to a page. joey still hands out `CAP_HW_CREATE`, as before.
- **I-12**: programs run from the system's disk (`/goroot/bin`). It is mounted like the pool, by a 9P attach of joey's, and with the same right to
  back an image. The files are the system's by owner and mode, and the disk takes no writes, so no page that is mapped can change under a program.
- **I-23**: the second stratumd holds a key that is public. It can read what everybody has, and nothing of the pool.
- **I-28, I-3**: the unions are made of ordinary mounts, by joey, before any session starts.
- `/srv/system-fs` is posted by joey's child as `/srv/stratum-fs` is, and has the same bound on who may attach.

## 7. An update and the way back, on the Mac

Voted on 2026-12-26 (M148 to M151): a key of one's own in a file beside the disk; the copy from before an update stays until the next one; no second
question after "Install Update"; and whoever has authority through `imperium` may put files of their own in front of the system's.

### 7.1 What is where

In `~/Library/Application Support/Thylacine`:

| Path | What | Who writes it |
|---|---|---|
| `versions/<sum>/` | `kernel/thylacine.bin`, `ramfs.cpio`, `fixtures/system.img` of one bake, by the first 16 digits of its SHA-256, and `made-from`, which has all of them | the app, once; nobody after that |
| `system/pool.img` | the person's disk, 64 GB in appearance (vote M140) | the guest |
| `system/pool.key` | what opens it, mode 0600 | `stratum-mkfs`, once |
| `system/version` | the page about the system: below | the app |
| `system/ramfs-<sum>.cpio` | the version's archive with `pool.key` in it as `bin/system.key` | the app, anew for each version |
| `system.<n>/` | another system that is kept: the same files | |

A version is unpacked from the app's bundle, under another name first, and takes its own when it is on the disk. One that no system names any more is removed,
after an update that worked or did not, after a removal, and at the app's start.
The archive has the version in its name, so that the one rename of the page changes both at once. It is made from the other two whenever it is not there.

The page `version` begins with `thylacine system 1`, and has a line for each of these. A line that an app does not know stays in it.

| Line | What it says |
|---|---|
| `version`, `build`, `app` | the sum of the version that it starts with, the number of its build, and the app that brought it |
| `offered` | `new`: no machine has started with that version; `no`: one has, and none has asked for a name; `yes`: one has asked |
| `made`, `updated` | when the disk was made, and when the version took the place of another |
| `before <n> <word>` | the copy from before that is `system.<n>`, if that one's page has the same word in `copy` |
| `over <n> <word>` | a copy that goes as soon as it can: the one that an update has begun with, and then the one from before the last |
| `copy <word>` | this system is such a copy, and no machine has started with it since |
| `declined <sum>` | the person went back from that version, or with an app that brought it: it is not put in again by itself. A line for each |

The words are drawn at random. The numbers are used again, and by a number alone the app would take one system for another, and remove it.

### 7.2 A person's own disk

The bundle carries no pool. It carries `stratum-mkfs`, a program of its own like the helper (GPLv3, with the source offer that Stratum has already;
`macrunner/disk-maker.sh` builds it with libsodium in it, from the commit of Stratum that the guest's file server comes from). At the
first start the app runs it: a pool of 64 GB takes 0.06 s and 1.3 MB of the Mac's disk (measured on an M2). It draws the key from macOS, and no two people have the same.
The cipher is `xchacha20-siv`, not the `aegis256` that the system's disk and every other pool of the build have. A pool's nonce is made of
where a block lies, the pool's number, and a count that begins at 1 at each start. A way back (7.4), or a folder that comes from a backup, leaves two
copies of one disk that both go on writing under one key, so the same nonce comes twice. AEGIS then gives away what the two have in common and what
not, to whoever can copy the folder; of XChaCha20-SIV they learn only whether two blocks are the same. It is slower, some 380 MiB/s a core on an M2,
and a pool keeps its cipher for good.

The names, owners and places of the files go into a part of the pool whose size is fixed when it is made: `stratum-mkfs` gives a disk of 64 GB
2 GiB for them. A small file takes about 1000 bytes there (measured: 16425 files of 3000 bytes filled 16 MiB), so the disk holds some two million
files, and files of 32 KiB on average fill both parts together. With no place left a new file is refused as on any full disk; deleting files makes
room again. Stratum walks on through that part as it writes, some 96 KiB a commit, and begins at its front again at each start: a machine that
runs for long brings the 2 GiB onto the Mac's disk too. A start with two million files takes Stratum some 48 MB more of memory for a while.

The archive of a version has no `bin/system.key`. The app copies the archive (a clone, so it takes no room), takes its last member off, which only says that it
ends, and writes the key's member and that one again behind it. The kernel reads one archive, as before. A version that has a `bin/system.key` is one for
the harness, and pack-guest.py refuses it.

The pool is empty, and joey makes what a pool has to have: `/thylacine-version`, from the system's disk, with the pool's line (section 4); `/tmp`; and `/var/lib/corvus` with the word
that nobody owns this system yet, which is what lets the first start ask for its owner. The order matters, since that word gives a system away.
joey does it only in a pool whose top directory has nothing in it. It makes `/being-made` first and takes it away last, and a pool that still has that
name is filled again. Stratum's commits are of everything up to one moment, so a cut leaves a pool that is empty, one with that name, or a whole one.
The word goes only into a directory of corvus's that has nothing else in it: a system with an owner does not get another one because of a file in its top.
A pool that cannot be read is left as it is, and the start says so. `/lib/aurora` is made too, empty: aurora takes its defaults without a file, and
writes one there when somebody changes something. An image for people is baked with such an empty pool, so the harness starts what people start.

### 7.3 An update

The app sees at its start that its bundle's version is not the one `system/version` names. Then, before the machine starts:

1. A machine that was put away goes on, with ITS version, which is still in `versions/`, and nothing is changed under it. If it cannot go on, as after most
   updates of the app, whose helper is another one then, the start is one from the beginning, and what follows is done.
2. What an update that was cut short has left is removed, and `versions/<new>` is unpacked.
3. The page gets `over` with a free number and a new word, and the system is copied to `system.<n>`: clones of the disk and the key, and a page with `copy` and the word.
4. The page is written anew: the new version, `offered new`, and `before` with the copy. This is the step that decides, and it is one rename.
5. The copy from before the last update is removed (vote M149), and every version that no system names any more. The kept systems that are no such copy stay.
   An app that was killed before this does it when it starts again.
6. The archive is made, the page says `offered no`, and the machine starts. When the guest asks for a name, in the line that login or the first start writes to the log
   (`login: asks for a name`, `founding: asks for an owner`), the page says `offered yes`.

Each step is on the disk before the next begins, and each can be done again. The host tests end the app before every one of them, or have the disk
refuse from there on, and find the old system or the new one, whole, and the next start goes on. If one fails, the system starts with the version that it had, the person is told why, and the next start tries again.
On a disk that cannot make clones there is no update, and that is what they are told: a second whole copy may not fit, and would take minutes. The app tries it
with the key before it unpacks anything.

A small window says how far it is, and the main one's title says that a new version starts until the guest asks for a name. There is no question (vote M150).

**When no guest has asked for a name** since the update, though one has started, the next start asks: go back, try again, or quit. With nobody to answer it tries again.
A newer version that is there by then goes in without a question, and the copy stays the one from before the first of the two: one that never asked for a name is
nothing to go back to.

**When files of the system's own version are gone** and the app has the same one, it puts them back in the same way, without a copy. A machine that was put
away does not go on then: it cannot without its kernel and its archive, and with the disk put back that one is another file. So the person is asked before.

### 7.4 The way back

"Go Back to Before the Update of <date>..." in the System menu. The machine shuts down in order, `system` and the copy trade names in one step
(`renamex_np` with `RENAME_SWAP`), and the machine starts. What was written since the update is in the other one, which is kept in its turn, so
the way back has a way back. The alert says so, with the date. It is the change to another system that the menu has had, with another text.

After it the app's own version is newer than the one the system starts with, and the app does not put it in again by itself: `declined` says which sums
were gone back from. The app's own is among them also when the updated system had one between the two, for the person asked for the system from before.
The menu has "Update to This Version's System..." for that, and the next version of the app is a new one. The one that was gone back to is no copy
any more once a machine starts with it, since somebody works in it then.

"Remove the Copy From Before the Update (1.2 GB)..." says what the file holds that nothing else shares, and asks. The number is what the removal would give back.
Every other system that is kept has a line like it, "Remove the System of <date> (...)...".

**An app that is older than the system** (somebody put an old copy back) starts the system with the system's own version, which is in `versions/`. Which of two
is older is told by the number of the build that the manifest has. A system is never taken back without being asked.

### 7.5 Another empty system

"Start With an Empty System..." makes one beside the present one, as vote M142 has it for test versions. It is what is left for a
pool that this version's Stratum does not open. No such pool was given out: from the beta on every format is opened (vote M143).

### 7.6 A file of the host owner's in front of the system's

`imperium` gives a session `CAP_DAC_OVERRIDE`, which no file's mode stops (`imperium dac`, or all of it). Three things kept it from putting a file into `/lib`, and none of them was the file server
(operator votes M151 of 2026-12-26 and M158 of 2026-12-29):

- **The kernel** refuses a create through a 9P session to anybody who is at neither of its two ends (IDENTITY-DESIGN M7), whatever their authority, since the server
  stamps the new file with the session's credential and not with the caller's. For somebody with that authority the file being the system's is right, as a
  file that root makes is root's. So M7 lets them create through a session whose two ends are both the system, and the file belongs to `system`. That the system
  attached the session is not enough: login attaches every home so, and the home's server would give the file that person's name. There it stays refused, and so
  it does through a relay to another machine's server. Nobody else gains a create.
- **The union** had no member that takes a create. The pool's directory is in it as the covered one, since it is the place that the system's is mounted on, and a covered
  one takes no create. `mount(d, d, MREPL|MCREATE)`, Plan 9's `bind -c d d`, says that it does (ARCHITECTURE 9.5, "A directory mounted on itself"). joey makes that
  mount at each directory that the two disks share, and puts the system's behind it. No flag and no call is new.
- **A directory that only the system's disk has** has no place in the pool. joey makes the same directories in the pool, for `/lib` and `/etc` (a dozen) and for `/manual` and `/deck`
  at the top, and binds the two as a union even when the pool's is empty. `/goroot` stays the system's alone, whole.

The system's own file stays as it is under the host owner's, and is there again when theirs is removed. A remove or a rename of a system's file is refused, as its disk takes no writes.

**A name that the system has is replaced by a rename, not by a write.** To open `/lib/beacon/verbs` finds the system's file, also with a create, and to write it is refused as read-only. A
new name is made in the pool's directory, and a rename stays in the member that holds its source, so `cp` to a name of one's own and `mv` over the system's name puts the file in front. An
editor that writes in place, as nora does, says that the file is read-only.

### 7.7 What an older version wrote

It has to be read by every later one: Stratum's pool, and corvus's identities, clearances and wraps, the founding's
mark, aurora's config, and Halcyon's and nora's files in a home. The pool of each version that was given out is kept as a file of
its release, founded and with a home in it. A scenario starts every later build on each of them.

The scenario is `ls-kept-disk`, on the image for people. It makes such a disk with the build that it is run on: the console's theme, an owner with a key for
`imperium`, the session's theme and a layout, a tree of files, a script for the start of the session, a changed file of the system's. `LS_KEEP_DISK` names a
directory to leave it in: `pool.img`, `pool.key`, and the page `kept`, which says which archive made it, who the owner is with all their secrets, what
the disk `has`, and with which older disks the build was `tried`. Before that it starts three times on a copy of each: the owner logs in and changes something; the
session is as it was left; the phrase opens the account, and what both builds have written is there. Its own disk comes first. A check that fails on that one says
nothing of an older one. The directory appears after the last start, so a run that fails leaves none.

`macrunner/updates/kept-disk.sh fetch` gets the disk of each version that is out, and ends with an error if one has none. Then it writes the page `out`, which names
those versions. The scenario starts nothing without that page, with a disk missing, or with one there that the page does not name; the word `none` in
`LS_KEPT_DISKS` says that no older one is meant, and goes on the new disk's page as such. `release.sh` takes the directory (`--disk`), makes one file of it for the
release, and makes no release for people without it, with a disk that another guest has made, or when a version is out by then that is not on the page's line `tried`.

What a disk has is on its page, so a later scenario can put more on its own and ask an older one for what that has. A thing on the page that the scenario does not
know is a failure, and so is one that it did not look at. What the first version's disk has, every later one has to have. Not kept are programs that people built with an older Go: which of those a newer kernel has to run is a promise that nobody has made yet.

## 8. What proves it

- The build: a path on the wrong disk, a path that no rule knows, and a name on both disks each end it. The three are planted in the host test.
- joey: a scenario starts with a disk of another build, with one that says that it is the pool, with a copy of the right one and its key in the pool's place, with none in the named slot, and with one that cannot be read, and sees the one line each time.
- The unions: a file of the host owner's in `/lib/halcyon` is found first, the system's other files stay, and removing it brings the system's back.
- The disk takes no writes: its bytes are the same after the whole gate as before.
- The second daemon's cost, measured on the image for people against the one from before (2026-12-26, M2, 2 GiB, HVF): in eight starts each the first
  question came 1.55 s after the kernel's first line with two disks and 1.54 s with one (medians). In a session the two servers hold 7.0 MiB and the one
  held 7.7; after a build with Go it is 109 MiB on both. The most is more than before: each server has its own cache of up to 128 MiB.

## 9. What the operator decided

The four questions that stood here were answered on 2026-12-26, all as recommended (votes M148 to M151): a key of one's own from the beta on,
in a file beside the disk; the copy from before an update stays until the next one, and the menu says its size and can remove it; no second question; and
whoever has authority through `imperium` may put files into the pool's own directories. A passphrase that opens the pool at each start (INSTALLER 7) stays a later step.

## 10. Order

1. Stratum: the slot's page and the path (Stratum's main, 595d6ff8). 2. The build's two pools and `run-vm.sh`. 3. joey: the second server, the check, the binds.
Steps 2 and 3 land together. 4. The harness and the app attach the disk. 5. The app's versions, the copy and the way back (7.1 to 7.5; 7.6 is not built). 6. The kept pools (7.7).
