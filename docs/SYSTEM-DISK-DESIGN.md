# The system's files on a disk of their own

Status: sections 2 to 6 are built, section 7 is not. Voted by the operator on 2026-12-25 (M143): from the Mac app's beta on, the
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
| `/thylacine-version` | both | the system's says which build the disk is of (section 4), the pool's which one made the pool |
| `/goroot` | system | Go's tree and the tools beside it |
| `/lib`, but `/lib/aurora` and `/lib/pouch-links` | system | defaults: Halcyon, DOSBox, beacon, ndb |
| `/lib/aurora/config` | pool | aurora writes it at every change of the F10 menu, so it is state |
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

The ramfs has a file `/bin/system-disk.version` with the text of that disk's `/thylacine-version`: a sentence, the commit, and a number
drawn for that bake. joey compares the two before anything of the disk is bound. The three things of one version, kernel, ramfs and
system disk, belong together, and the app keeps them in one directory. A mismatch is a mistake of whoever made the machine, and it is said in one
line and ends the start:

    joey: the system's disk is of another build than this kernel's files FAILED

A ramfs without that file has no system disk, and everything is in the pool, as today. That is how a Pi's image and an older
pool go on, and how this can land in steps.

## 5. The tree

The pool stays the root, as voted. After the pivot joey binds, in this order:

1. `/srv` and `/bin`, as today;
2. each top directory of the system's disk: if the pool does not have it, or has an empty one, joey binds the system's
   directory there whole, and makes the mount point first. If the pool has files in it, the two become a union, the pool's first;
3. the rest of what it binds today: the initrd's `/lib` in front of the two, `/proc`, `/ctl`, `/dev`, `/hw`, `/env`.

A union of ours is one level deep (ARCHITECTURE 9): a pool that has `/lib/halcyon` would hide all of the system's
`/lib/halcyon`. So where both have a directory of one name, joey binds a union there too, and goes on below it. It goes only
where the POOL has directories, so the work is bounded by what the host owner has put there and not by the system's tree. In a fresh
pool that is `/lib` alone: `/lib/aurora` is below it, and the system's disk has none.

The result is the vote's rule: the host owner's own `/lib/halcyon/session` is found before the system's, file by file, and taking it
away brings the system's back.

**Nobody can write to the system's disk, and a create in a union needs a member that takes it.** None is marked so today, and a create in `/lib` is
refused. How a host owner adds a file of their own is section 9, question 4.

**What the pool has in the way stays in front, and the start goes on.** A file, a link or a FIFO with the name of a directory of the system's, a
directory that cannot be opened, too long a path (160 bytes), more than 47 below the top: each has one line, and the
system's is not seen there. A directory that does not say what is in it, one that joey may look for no name in, or one that is too deep (8), goes in front of the
system's all the same, and its line says that a directory in it hides the system's of that name. The system's files are found there by name, also by
somebody whom the pool's directory keeps out; a list of the two is asked of the first, so `ls` is refused to them. No pool out of a bake has such a line, and the gates take one for a failure. To end the start for it would leave nobody a way to mend it from inside. What is wrong with the system's own disk
does end the start.

A directory that is in the pool only because an older system put it there would hide newer files. That is why the pool gets no
system file at all from the first beta on: there is no old copy to tell from one that somebody changed.

## 6. What it means for authority

- **I-34, I-5**: a stratumd's right to the hardware shrinks from the bank to a page. joey still hands out `CAP_HW_CREATE`, as before.
- **I-12**: programs run from the system's disk (`/goroot/bin`). It is mounted like the pool, by a 9P attach of joey's, and with the same right to
  back an image. The files are the system's by owner and mode, and the disk takes no writes, so no page that is mapped can change under a program.
- **I-23**: the second stratumd holds a key that is public. It can read what everybody has, and nothing of the pool.
- **I-28, I-3**: the unions are made of ordinary mounts, by joey, before any session starts.
- `/srv/system-fs` is posted by joey's child as `/srv/stratum-fs` is, and has the same bound on who may attach.

## 7. An update and the way back, on the Mac

`versions/<sum>/{kernel, ramfs.cpio, system.img}`, cloned out of the app's bundle at a version's first start: on APFS that takes no room, and it stays
when the bundle is replaced. The person's own: `pool.img`, its key, and `version`, which names one of those directories. Each step
is on the disk before the next begins:

1. the machine is off and no saved one waits; a machine that was put away goes on with ITS version, and the new one begins at the next real start;
2. `before/`, a clone of `pool.img` with the old version's name, made as `.new` and traded by a swap;
3. `version` names the new one, by a rename;
4. the start; when the guest says that a login is offered, `version` is marked as good.

A cut between 2 and 3 leaves a copy that nobody needs. If 4 does not come, the app asks: go back, or try again. Before a login
nothing can have been written that is lost by going back. Later it would be, and the app says so with the date.

**The update that brings the disk itself.** A machine that an app from before put away was one without this disk and with other slots for the
two it had. It cannot go on in the new one: it is a start from the beginning, with a notice (vote M145). No app that saves was given out before.

What an older version wrote has to be read by every later one: Stratum's pool, and corvus's identities, clearances and wraps, the founding's
mark, aurora's config, and Halcyon's and nora's files in a home. The empty pool of each version that was given out is kept as a file of
its release, and one more with a home in it. A scenario starts every later build on each of them.

## 8. What proves it

- The build: a path on the wrong disk, a path that no rule knows, and a name on both disks each end it. The three are planted in the host test.
- joey: a scenario starts with a disk of another build, with none in the named slot, and with one that cannot be read, and sees the one line each time.
- The unions: a file of the host owner's in `/lib/halcyon` is found first, the system's other files stay, and removing it brings the system's back.
- The disk takes no writes: its bytes are the same after the whole gate as before.
- The second daemon's cost, measured on the image for people against the one from before (2026-12-26, M2, 2 GiB, HVF): in eight starts each the first
  question came 1.55 s after the kernel's first line with two disks and 1.54 s with one (medians). In a session the two servers hold 7.0 MiB and the one
  held 7.7; after a build with Go it is 109 MiB on both. The most is more than before: each server has its own cache of up to 128 MiB.

## 9. Open, for the operator

1. **A key of one's own.** With the system out of the pool the app can make a person's pool at the first start and draw its key on that Mac. It
   ends the shared key of vote M127, and takes a Mac build of `stratum-mkfs` in the bundle. Recommended: yes, for the beta.
2. **How long the copy from before an update stays.** Recommended: until the next update makes its own; the menu says its size and can remove it.
3. **Whether an update asks.** Recommended: it starts by itself at the next start and says so in one line.
4. **Who may add a file to the system's tree.** Nobody can create one in the pool's `/lib` today, elevated or not. Recommended: whoever has conferred
   authority by `imperium`, into the pool's own directories.

None of the four is needed for sections 2 to 6.

## 10. Order

1. Stratum: the slot's page and the path (Stratum's main, 595d6ff8). 2. The build's two pools and `run-vm.sh`. 3. joey: the second server, the check, the binds.
Steps 2 and 3 land together. 4. The harness and the app attach the disk. 5. The app's versions, the copy and the way back. 6. The kept pools.
