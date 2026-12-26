---
id: chg-2026-12-26-lost-output-is-no-success
type: chg
title: "Output that nobody took is no success, in every coreutil, curl and wget; echo's line is one write"
date: 2026-12-26
arc: arc-mac-runner
commits: ["3b8005c14", "767a748b7"]
touched:
  - sub-coreutils-filters
  - sub-coreutils-lib
  - sub-coreutils-presenters
  - sub-kernel-dev
  - sub-kernel-devdev
  - sub-libthyla-rs
  - sub-net-clients
  - sub-stratum-boot
  - sub-utopia-eval
  - sub-utopia-interactive
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
The dossiers had named the sweep as owed since the filters got theirs: fifteen tools that say one thing, `seq` and `yes`, and the network tools dropped the error of a write, so `echo x >> notes` on a full disk lost its bytes with status 0. They all go through `OutSink` and `finish` ([[sub-coreutils-filters]], [[sub-coreutils-presenters]]). What keeps it so is a host test that reads the crate's sources and refuses the calls that drop an error. curl and wget do the same ([[sub-net-clients]]).

A close counts as a write. The system's own mount is attached loose: the kernel gathers what is written and sends it at the last descriptor's close, and nobody is told of what an exit closes. `finish` closes stdout and counts its error; cat, head, tail, nc and con end through `usage::close_stdout`; ut closes its own at its end and looks at the close of the copy that it keeps for a command (`Child::lost`, [[sub-libthyla-rs]]). A home and a session's /tmp are attached strict, where the server answers each write.

nc and con print and send. A reader that leaves while input is owed ends them with a line and status 1, for that input is lost ([[sub-coreutils-lib]]).

`echo` wrote each word, blank and newline by itself. To a file that is all one. To a control file each write is a command, and `echo a b > ctl` was three. Its line is one write now. Two scenarios had rested on the old way: ls-gfx-mode's write of a mode was cut up before it could be judged, and the mode it named, 1 by 1, is refused for its size whoever asks. It names a mode now that the settings set later in the same run, and is red when the compositor's check of the writer is taken out.

ut gives the reason of a refused redirect in the system's words ([[sub-utopia-eval]]).

`/dev/full`, which every one of these tests writes to, answered as a broken disk does (EIO). It says ENOSPC now ([[sub-kernel-devdev]]).

Review PP (Opus 5.6 on Opus, 0/0/3/6, together with [[chg-2026-12-26-a-kept-copy-under-every-name]]) changed this most. The device had been cured in `kernel/full.c`, a leaf that stands for itself, while the `/dev/full` of a program is `kernel/devdev.c`'s; GitHub's run of the kernel suite said the same an hour later. That a close can refuse what a write had taken was known to `tee`, `cp` and `curl -o` and to nobody else. And nc's silence for a reader that has left was wrong where input was still owed.

Review QQ, of the cures (Opus 5.6 on Opus, 0/0/1/4 over both records), found that the new witness of a refused close could show nothing: the kernel gathers writes only for a server that has answered Twalkgetattr, and coreutil-smoke's own server refused that request, so the refusal would have come at the write. It answers now, and the first check asks that the kernel did gather. `curl -s` had a line to say when the refusal came at the close. A loss that ut hears itself is counted for the element of the pipeline that it belongs to, so `?|` tolerates it. And nc ended in silence and with 0 when the connection was reset: it says `the connection broke off` and gives 1.
