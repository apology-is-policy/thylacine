---
id: chg-2026-12-26-a-kept-copy-under-every-name
type: chg
title: "nora finds a kept copy under every name of its file"
date: 2026-12-26
arc: arc-mac-runner
commits: ["a9a6e6956"]
touched:
  - sub-libthyla-rs
  - sub-nora-host
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
A text that nora could not save is kept in a copy and offered when the file is opened again. The copy was named after what had been typed, so a file behind a link and the same file by its own name had copies that did not know of each other, and `a%b` and `a/b` could have had the same one. The copy goes by the file's whole real name now ([[sub-nora-host]]), and whoever looks computes the places again: an index in the home was thought of and left out, for it would be one more file that a full disk refuses.

`File::reached_by` ([[sub-libthyla-rs]]) is SYS_FD2PATH. The name it gives is best effort, so nora opens it again and compares the device and the number before it goes by it.

Limits: a copy in the working directory is found only from there, a second bind of a file is another name, and that a link is one has no witness in a guest, where no program can make a link: the scenario uses those that the boot probe leaves.

Review PP (Opus 5.6 on Opus, 0/0/3/6 over this and [[chg-2026-12-26-lost-output-is-no-success]]) found that the place beside a link itself had gone, where a copy had been kept when nothing else would take it; it is the last place now, under the link's own real name. It found, too, that the copies which an earlier nora left at home for names with `=` or `%`, or for files behind a linked directory, are found no more. That stays, and the dossier says it.

Review QQ, of the cures (Opus 5.6 on Opus, 0/0/1/4 over both records), had one point here: a copy beside a link is found by the link's name and not by the file's, and the dossier had not said so.
