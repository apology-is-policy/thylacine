---
id: spec-pool-counts
type: spec
title: "pool_counts.tla"
models: [sub-kernel-mm-phys]
pins: [inv-i32]
cfgs:
  - "pool_counts.cfg -- clean: a pool of four, two whose pages come and go, eight moves, two questions; TypeOk + NotRefused + NoMoreThanThereIs (492 distinct states)"
  - "pool_counts_reached.cfg -- red on purpose: who asks of a full pool with spare pages is told yes (Reached fails)"
  - "pool_counts_reached_no.cfg -- red on purpose: somebody is told no (ReachedNo fails)"
  - "pool_counts_refused_buggy.cfg -- two words, and a question asked again behind the give-backs under way (NotRefused counterexample)"
  - "pool_counts_look_buggy.cfg -- two words, and a page that comes in as spare before it is charged (NoMoreThanThereIs counterexample)"
gate: "any change to what the pool counts as charged or spare, to the step in which a page moves them, or to give_back_helps -- specs/check-pressure.sh"
created: 2026-12-30
updated: 2026-12-30
---
## Abstraction

The pool's word, what programs really have, two movers (a program's page, an image that gets its first user or loses its
last, a cache's page in or out), and one who was refused and asks whether a give-back can help. `could` remembers whether
that one had room without the spare pages at every moment since the question.

`BUGGY_TWO_WORDS` is the code as it was until 2026-12-30: each count a word of its own, a page between them for a moment, and a no
asked again once the give-backs that were under way are over. The model is kinder to it than the machine was, for a look
reads both words in one step.

## What it pins

- **NotRefused** -- a no is right: whoever is told it had, at some moment since the question, no room even without the spare pages.
- **NoMoreThanThereIs** -- charged less spare is never less than what programs have, so no look at an account promises a page too many.

## What it cannot see

Who is told of a level ([[spec-pressure]]), the search behind a yes, with its steps and its end, and the blocks of the
machine. `phys.a_search_looks_again`, `phys.who_finds_nothing_waits` and `phys.a_page_on_its_way_out_is_had` have those.
