---
id: spec-pty-stop-post
type: spec
title: "pty_stop_post.tla"
models: [sub-kernel-jobctl, sub-kernel-notes]
pins: [inv-i20, inv-i9]
cfgs:
  - "pty_stop_post.cfg -- clean, 2 threads, 3 keys, 2 masked waits a thread: TypeOK + NoStopSleptOver + OneStopForOneKey (2736 distinct, 7694 generated)"
  - "pty_stop_post_buggy_ask_once.cfg -- the poster does not ask again: NoStopSleptOver violated"
  - "pty_stop_post_buggy_ask_early.cfg -- the second answer is read before the post: NoStopSleptOver violated"
  - "pty_stop_post_buggy_stop_anyway.cfg -- the poster stops though a thread has taken the note: OneStopForOneKey violated"
  - "pty_stop_post_buggy_look_blind.cfg -- a call that goes on to its wait leaves the note it found: NoStopSleptOver violated"
  - "pty_stop_post_reach_taken.cfg -- red on purpose: the clean model reaches a note taken back by its poster"
  - "pty_stop_post_reach_beaten.cfg -- red on purpose: it reaches a note that a thread took before the poster could"
gate: "any change to job_stop_cb, to proc_tty_susp_would_stop_locked, or to the order of the mask and the look in notes_wait_mask_begin; specs/check-pty.sh runs every pty cfg, pins the clean counts and judges each red one by the property it violates"
created: 2026-12-26
updated: 2026-12-26
---
## Abstraction

One Proc whose threads mask the terminal's note family and enter waits with a
mask that lets it in, and one poster of a suspend. A thread's wait is three
steps: the mask goes in, one look at the queue, then the tail or the sleep. The
poster's work is four: the first answer from the masks, the post, the second
answer, and the note taken back with the stop applied. Each step that holds the
queue's lock in the code is one action here.

[[spec-pty-stop]] is the neighbour that says who holds a stop, and
[[spec-debug-stop]] the one that says how a thread parks. This one ends where a
stop is applied.

## Action-site map

| Action | Site |
|---|---|
| `Swap`, `Look` | `notes_wait_mask_begin`, `notes_wait_suspend` |
| `LookTakes` | `notes_wait_mask_begin`, for a call that goes on to its wait: behind a caught note, or with no note table |
| `Tail` | the stop arm of `notes_deliver_at_el0_return`, then `proc_job_stop_self` |
| `Ready` | the wait's own end, `notes_wait_mask_end` |
| `Ask`, `Post`, `AskAgain`, `Take` | `job_stop_cb` |

| Invariant | Obligation |
|---|---|
| `NoStopSleptOver` | with the poster done, no thread sleeps with the family let in while a suspend note lies in the queue |
| `OneStopForOneKey` | every key is a stop, a queued note, or went with another key's stop |

**Beneath the model:** a handler or a notes descriptor (the default does not
apply then, and the note is the program's), a handler that changes between the
two answers, a queue without room, the orphan rule, and death. Posters are
serialized by [[lock-proc-table]], and no program can post a `tty:` note, so one
poster is enough.
