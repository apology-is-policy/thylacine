---
id: dec-2026-12-29-try-stops-at-the-first-failure
type: dec
title: "In ut, a `try` block ends at the first command that fails"
date: 2026-12-29
status: standing
decided-by: user-vote
affects:
  - sub-utopia-eval
created: 2026-12-29
---
## Fork

`try { a; b; c } catch { ... }`: UTOPIA-SHELL-DESIGN 7.7 said that `catch` runs if any command in the block fails, and not whether the block ends there. As built, only the last command counted: a failed `a` was passed over in
silence, and `try { cmp a b; echo same } catch { echo differs }` said "same" of any two files.

## Options

End the block at the first failure. Run it to its end and then `catch`. Leave it as built and correct the text.

## The call

The operator, 2026-12-29 (vote 51), as recommended: end it at the first failure.

## Rationale

The design says so of functions already (8.3), and a try block works that way in most languages and in the shells that have one (es, YSH). Run to the end, `b` and `c` would act on the result of a step that failed, and it would need a
rule for which failure `catch` is told of.

## Consequences

A function called in the block ends at its own first failure too, at the prompt as well. `return`, `break`, `continue` and `exit` are no failures any more, whatever status they carry. An empty `catch` succeeds, since 8.1 calls the pair
the way to suppress a failure. No script in the tree went on behind a failure in a `try`.
