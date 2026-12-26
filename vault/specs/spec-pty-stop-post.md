---
id: spec-pty-stop-post
type: spec
title: "pty_stop_post.tla"
models: [sub-kernel-jobctl, sub-kernel-notes]
pins: [inv-i20, inv-i9]
cfgs:
  - "pty_stop_post.cfg -- clean, 2 threads, 2 keys, 2 waits or mask changes a thread, 1 change of the disposition: TypeOK + NoStopSleptOver + OneStopForOneKey (331084 distinct, 1388001 generated)"
  - "pty_stop_post_buggy_ask_once.cfg -- the poster does not ask again: NoStopSleptOver violated"
  - "pty_stop_post_buggy_ask_early.cfg -- the second answer is read before the post: NoStopSleptOver violated"
  - "pty_stop_post_buggy_stop_anyway.cfg -- the poster stops though a thread has taken the note: OneStopForOneKey violated"
  - "pty_stop_post_buggy_look_blind.cfg -- a call that goes on to its wait leaves the note it found: NoStopSleptOver violated"
  - "pty_stop_post_buggy_one_look.cfg -- the tail puts the own mask back after its last look: NoStopSleptOver violated"
  - "pty_stop_post_buggy_reread_blind.cfg -- a disposition set to the default leaves the queued stop: NoStopSleptOver violated"
  - "pty_stop_post_reach_taken.cfg -- red on purpose: the clean model reaches a note taken back by its poster"
  - "pty_stop_post_reach_beaten.cfg -- red on purpose: it reaches a note that a thread took before the poster could"
  - "pty_stop_post_reach_retaken.cfg -- red on purpose: it reaches a note that a disposition change takes"
gate: "any change to job_stop_cb, to proc_tty_would_stop_locked, to proc_job_stop_queued and notes_disposition_reread, to the order of the mask and the look in notes_wait_mask_begin, or to that of the mask's return and the passes in notes_deliver_at_el0_return; specs/check-pty.sh runs every pty cfg, pins the clean counts and judges each red one by the property it violates"
created: 2026-12-26
updated: 2026-12-26
---
## Abstraction

One Proc with two threads, one poster of a suspend, and one change of the
disposition. Each thread has a mask of its own that lets the terminal's note
family in or holds it, and enters waits under that mask or under any other. A
masked wait is three steps: the mask goes in, one look at the queue, then the
tail or the sleep. The tail takes a note a pass, puts the thread's own mask back
and passes over the queue again, or re-issues the call. The poster's work is
four steps: the first answer from the masks, the post, the second answer, and
the note taken back with the stop applied. The change of the disposition is
three: the store, a scan of the queue, and the poster's question. Each step that
holds the queue's lock in the code is one action here, and a stop is applied in
a step of its own, under the poster's lock.

[[spec-pty-stop]] is the neighbour that says who holds a stop, and
[[spec-debug-stop]] the one that says how a thread parks. This one ends where a
stop is applied.

## Action-site map

| Action | Site |
|---|---|
| `Swap`, `Look` | `notes_wait_mask_begin`, `notes_wait_suspend` |
| `LookTakes` | `notes_wait_mask_begin`, for a call that goes on to its wait: behind a caught note, or with no note table |
| `TailTakes`, `Apply` | `notes_stop_take_locked` in `notes_deliver_tail`, then `proc_job_stop_self` |
| `TailHandler` | the delivery to a handler, up to `SYS_NOTED`'s restore |
| `TailPut`, `TailReissues`, `Enter` | `notes_deliver_at_el0_return`, `notes_call_settle` |
| `Ready`, `Unwound` | the wait's own end, `notes_wait_mask_end`; the end by a caught note, which keeps the mask |
| `Block`, `OwnMask` | any other sleep; `SYS_NOTE_MASK` and `rt_sigprocmask` |
| `Ask`, `Post`, `AskAgain`, `Take` | `job_stop_cb` |
| `SetRow`, `Scan`, `Retake` | the store, `notes_disposition_reread`, `proc_job_stop_queued` |

| Invariant | Obligation |
|---|---|
| `NoStopSleptOver` | with the poster and the setter done and the default in force, no thread sleeps with the family let in while a suspend note lies in the queue |
| `OneStopForOneKey` | every key is a stop, a queued note, a handler's, in the hand of the thread that will apply it, or went with another key's stop |

**Beneath the model:** a `tty:cont`, which drops a stop that is taken and not
yet applied, and the second stop note ([[spec-pty-stop-pair]]); the orphan rule; a fatal note, which goes before a stop
([[spec-pty-stop-left]]), and death; a notes descriptor, whose reader has the note;
a queue without room; a look of the setter's own, since the delivery of a one-shot
handler is past its tail's look when it stores the row. A handler runs in one step with the family held, though a
real one may wait in there. Posters are serialized by [[lock-proc-table]], and no
program can post a `tty:` note, so one poster is enough.

**What it found.** The first version had only threads whose own mask holds the
family, and its tail put the mask back in the same step as its look. It was
clean, and the code could still sleep over a stop in two ways: a timed wait that
another note ended returned to a mask that lets the family in, and a handler
that went away left its note behind as a default stop. A review found both by
running the kernel's own functions under a random schedule. The model names them
now as `BUGGY_ONE_LOOK` and `BUGGY_REREAD_BLIND`.
