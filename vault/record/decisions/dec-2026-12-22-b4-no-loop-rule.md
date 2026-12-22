---
id: dec-2026-12-22-b4-no-loop-rule
type: dec
title: "Hyphae offered into each other are not refused: an offer ends with its maker, and that is enough"
date: 2026-12-22
status: standing
decided-by: user-vote
affects: []
created: 2026-12-22
---
## Fork

The design ratified in [[dec-2026-12-22-b4-hypha-waterhole]] also refused an offer that
would close a loop of hyphae: an end could wait in one place only, a chain could not be
longer than 8, and one lock guarded all of it. That rule was written before the votes that
end an offer when its maker closes its end or exits. Once those stood, was it still needed?

## Research

[[spec-mycelium]] has both rules as switches. TLC, 2026-12-22, over two processes, two
hyphae, one waterhole and three offers:

- With the maker's rule alone every law holds, over 406,955 states, among them states in
  which two processes have offered two hyphae into each other.
- With the loop rule alone nothing leaks, but an object can remain that nobody living pays
  for.
- With neither there is a leak.

Linux keeps such loops and collects them, which has been exploited (CVE-2021-0920). Mach
refuses them when the message is sent.

## Options

Remove the refusal: no lock shared by all hyphae, two fewer errors, no chain limit that an
honest program could meet. Keep it: a second safeguard should the code that ends offers have
a bug.

## The call

Removed. The operator, 2026-12-22, vote 13, as recommended. They were told that the model is
small and that corona had not answered yet.

## Rationale

The refusal bought nothing the maker's rule does not already give. **If offers may ever
outlive their maker, a rule against loops has to come with that change.**

Corona agreed afterwards and named what the limit of 8 had also done: it bounded how deep a
release goes. A program picks the length of a chain of hyphae inside hyphae, so release works
from a list and never recurses, and the maker's count stays until the last release has given
its pages back (`docs/BROWSER-IPC-DESIGN.md` section 6.2).
