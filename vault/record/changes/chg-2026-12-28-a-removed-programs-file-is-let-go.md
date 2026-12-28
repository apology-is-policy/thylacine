---
id: chg-2026-12-28-a-removed-programs-file-is-let-go
type: chg
title: "The image cache lets go of a file that lost its name"
date: 2026-12-28
arc: arc-mac-runner
commits: ["6bff0c9c9"]
touched:
  - sub-kernel-burrow
  - sub-kernel-image
  - sub-kernel-ninep-dev9p
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-28
---
Found while the Mac app was used for an hour: each round builds a program, runs it and removes it, and the guest's caches filled with images of files that had no name. Reading both sides showed that those files were still on the disk as well. The cache holds an entry's file open, and Stratum keeps the bytes of an unlinked file while a fid has it open.

The first version marked the cache's entry and let a later lookup or removal take it. That left the common case, a program that is running when its file is replaced, to chance. In the second the mark belongs to the Burrow and its last drop asks the cache, as it did already for a file whose session has no holder. The third goes by that mark instead of by the file's number. My reason for it was wrong as I first wrote it: Stratum does not give a number out again while somebody has the file open. It does for an image that was made through a cached open, of which the server knows nothing, and the old program's end would then have thrown out the new one's text.

The review found no order that frees twice or never. It found that the cache read an image's two counts one after the other. That had been harmless, and written down as harmless, until this change gave every last drop of a marked image a reason to ask the cache again: the cache's own drop could then not be the last, and its loop came to run inside itself, on a stack that the gate had not counted. The counts are one read now. It found too that nothing would have noticed a later change that splits one of the two holds this rests on, so a test makes the three orders happen.

An image in use could have been taken out of the table at once. It is not, because a cached image's pages are charged to nobody and the table's 128 places are what bounds them.

In a guest with a pool of 2.4 GB, a program of 200 MB was run and removed twenty times. The kernel before this had a full disk in round 11; with this one all twenty went through.
