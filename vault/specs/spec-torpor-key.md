---
id: spec-torpor-key
type: spec
title: "torpor_key.tla"
models: [sub-kernel-torpor, sub-kernel-waterhole]
pins: [inv-i9, inv-i32]
cfgs:
  - "torpor_key.cfg -- clean, 1,817,366 distinct states and 16,561,837 generated, both pinned (2026-12-22). The design: a word in shared memory is keyed by the memory's number and the offset in it, and a sleeper holds nothing. Two spaces, two words each, two waiters, three memories over two addresses."
  - "torpor_key_reused.cfg -- Not a bug: the control. The clean cfg reaches a sleeper whose memory is gone and whose address holds another. Expected: NeverReused VIOLATED."
  - "torpor_key_buggy_space.cfg -- Every word is keyed by its space and address, as before B-4. Expected: KeyIsTheWord VIOLATED."
  - "torpor_key_buggy_no_offset.cfg -- The key names the memory and not the word in it. Expected: KeyIsTheWord VIOLATED."
  - "torpor_key_buggy_addr.cfg -- The key is the memory's kernel address, with no reference. A new memory there takes the old one's sleepers. Expected: KeyIsTheWord VIOLATED."
  - "torpor_key_buggy_hold.cfg -- The same with a reference. The key is right, and a sleeping thread keeps memory that nobody is counted for. Expected: Counted VIOLATED."
gate: "any change to what a futex word is keyed by, or to a type of memory that spaces share; specs/check-torpor.sh runs every cfg of torpor.tla and torpor_key.tla, pins the clean counts and judges each red one by the NAME of the property TLC reports"
created: 2026-12-22
updated: 2026-12-22
---
## Abstraction

What [[spec-torpor]] takes as given: a wait and a wake on one word meet in one bucket. Memories are
made, mapped at any address of any space, unmapped, closed and freed, and the kernel address of one
is used again. The model knows which word a sleeper meant; the kernel compares keys. The two must
agree for every sleeper and every address mapped now.

Not modelled: the hash; a mapping replaced between the key and the read of the word, which the
program does to itself (`torpor.word_replaced_under_the_wait`); a space's own name, which outlives
every wait of its threads.
