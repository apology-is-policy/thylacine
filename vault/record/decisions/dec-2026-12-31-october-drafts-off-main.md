---
id: dec-2026-12-31-october-drafts-off-main
type: dec
title: "Astra's drafts and gate logs of October leave main and stay in its history"
date: 2026-12-31
status: standing
decided-by: user-vote
affects:
  - sub-kernel-loom
created: 2026-12-31
---
## Fork

`work/oct5-as-r9` held the drafts, scripts and raw logs of the async service work of October: 18,447 files, 312 MB of content, in every
checkout of the repository. No build and no test of `tools/` reads it. Documents and dossiers name it as evidence, and the mutant drivers of the Loom client read a few source files in it.

## Options

Keep it; take it off main and leave it in the history; or cut it out of the history too, which would need a forced push.

## The call

The operator, 2026-12-31 (vote 248), as recommended by Main: off main. The history stays as it is.

## Consequences

A path under `work/oct5-as-r9` in a document is read from the last commit that has all of it:
`git show 1e9dd67b1:work/oct5-as-r9/PATH`. The sources that lie directly in `astra-takeover/owned-clients` stay where they were: the mutant
drivers of the native Loom client (`work/oct12-na2b`, `work/oct12-na3`; GATES names them) count their planted faults in them.
A clone still downloads the content with the history; a checkout does not lay it down any more.
