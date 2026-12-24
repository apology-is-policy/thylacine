---
id: chg-2026-12-22-lent-crossings
type: chg
title: "A lookup takes no fid on its way through a mount"
date: 2026-12-22
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-kernel-stalk
  - sub-kernel-spoor
  - sub-kernel-dev
  - sub-kernel-ninep-dev9p
  - sub-kernel-ninep-client
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-22
---
A program that held all 1024 fids of its share could not `stat` or `access` a path that crosses a mount: the resolver bound one fid at the mount point and one at the mounted root, and gave both back. Main's exhaustion test found it.

The mounted root is now lent by the mount's source where the resolver only walks on from it or asks for its metadata, and the batched walk crosses from the identity the reply gave, without walking to the point again ([[sub-kernel-stalk]], [[sub-kernel-spoor]]). A crossing that costs two fids and four messages costs neither. A root that leaves the resolver is cloned as before, and so is every root of a session that has died: the clone fails there, where the attribute cache would have answered for a server that is gone.

Still taking a slot: a union's point, a symbolic link on the way, and the parent of a name that is made, removed or renamed.
