---
id: chg-2026-12-31-the-pools-counts-are-one-word
type: chg
title: "The pool's two counts are one word"
date: 2026-12-31
arc: arc-mac-runner
commits: ["42007c4fe"]
touched:
  - sub-kernel-accounts
  - sub-kernel-devctl
  - sub-kernel-mm-phys
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-31
---
Review RRRR played it by hand: two pages, each between its two counts at one of the two moments at which a request looks, and the request is refused with a page on its way back. Nobody has met it in use.

Review TTTT found nothing wrong in the kernel's code of it and six smaller things around it: a test that could go red on a right kernel, since it compared a level that other processors move; three places without a test (a look that reads the word twice, a cache's page that the machine does not have, a charge that would carry from one half into the other); /ctl/memory, whose two lines were of two moments; a planted fault that was not what its name says; a model's witness that asked an empty pool; and a dossier's old word. It also found that a program without a limit can be told too few pages for a moment, by the ledger that moves a step apart from the pool. That is older than this change, and the next one ends it.
