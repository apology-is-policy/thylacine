---
id: chg-2026-12-26-six-more-tools-say-what-was-lost
type: chg
title: "halcyon, lantern, manual, nocturne-vol, sntp and https say when their result was not taken; kaua's feature source stands alone"
date: 2026-12-26
arc: arc-mac-runner
commits: ["8576c4350"]
touched:
  - sub-kaua
  - sub-lantern
  - sub-libhalcyon
  - sub-manual
  - sub-net-clients
  - sub-nocturne-tools
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
What was left of [[chg-2026-12-26-lost-output-is-no-success]] outside of the coreutils. The six print their result through `io::OutSink` and end with its `finish`, so a refused write and a refused close are both `NAME: write error` and 1. What they say beside a result, such as halcyon's lines about a restored layout, stays best effort.

manual and lantern had an `OutSink` already and asked only `failed()`. That counts a reader that has left as an error, so `manual 10 | head -n 1` said `write error`, and it never closes, so the refusal of a gathered write went unheard ([[sub-manual]], [[sub-lantern]]).

kaua's `source.rs` called two functions that were compiled only with `backend`. Lantern takes `source` alone, and building it by itself failed. In a whole build cargo joins the features of all programs, and nora brings `backend` ([[sub-kaua]]).

`ut-errors` asks four of the six, in ten commands, each first with a stdout that takes it. sntp and https need a server on the net: they were run once by hand, with a stdout that takes the result and with `/dev/full`, and no scenario asks them.

Review RR (Opus 5.6 on Opus) read the six tools and kaua's feature together with the system's disk and found two comments that were not true any more.
