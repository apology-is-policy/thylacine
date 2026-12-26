---
id: spec-pty-stop-left
type: spec
title: "pty_stop_left.tla"
models: [sub-kernel-jobctl, sub-kernel-notes]
pins: [inv-i20, inv-i9]
cfgs:
  - "pty_stop_left.cfg -- clean, 2 threads, 1 key, 1 fatal note, 2 calls a thread: TypeOK + NoStopSleptOver + ReadyAnswers + OneStopForOneKey (609344 distinct, 2395830 generated)"
  - "pty_stop_left_buggy_commit.cfg -- the start of a poll that leaves a stop commits the death it is left for: ReadyAnswers violated"
  - "pty_stop_left_buggy_take_silent.cfg -- a wait for notes takes the fatal note and tells nobody: NoStopSleptOver violated"
  - "pty_stop_left_buggy_put_silent.cfg -- a wait for notes puts a stop back and tells nobody: NoStopSleptOver violated"
  - "pty_stop_left_buggy_any_thread.cfg -- the look for others leaves the stop when any thread lets the fatal note in: NoStopSleptOver violated"
  - "pty_stop_left_buggy_enter_blind.cfg -- the tail does not ask what the handler's mask holds: NoStopSleptOver violated"
  - "pty_stop_left_buggy_mask_late.cfg -- the handler's mask goes in a step after the look that chose the handler: NoStopSleptOver violated"
  - "pty_stop_left_reach_left.cfg -- red on purpose: a thread sleeps with both notes let in and queued"
  - "pty_stop_left_reach_split.cfg -- red on purpose: a look for others finds one thread that lets in the stop alone beside one that lets in both"
gate: "any change to notes_stop_take_locked, to the next mask that notes_deliver_tail hands it, to where notes_handler_mask_enter is called, to proc_job_stop_queued and its callers, or to notes_wait_take, notes_wait_untake and devnotes_read; specs/check-pty.sh runs every pty cfg, pins the clean counts and judges each red one by the property it violates"
created: 2026-12-26
updated: 2026-12-26
---
## Abstraction

One Proc with two threads, one suspend and one fatal note. Each thread has a mask
of its own over the two notes, and one in force: a poll's, a handler's or its own. A
thread makes calls: a change of its mask, a sleep, a poll with a mask, a wait for
notes that takes one and hands it over or puts it back, and a change of the
disposition that makes a queued suspend a default stop. A caught note may be there at
every tail, so a handler may come first with any mask that holds what the one in
force holds. A stop is applied and over in one step.

[[spec-pty-stop-post]] has the poster's race with a mask that opens; here the poster
is one step. [[spec-tail-order]] has the order of the tail's legs, without masks.

## Action-site map

| Action | Site |
|---|---|
| `Key`, `Fatal` | `job_stop_cb`; `notes_post` of a note whose default ends the program |
| `Swap`, `Look` | `notes_wait_mask_begin`: the mask goes in, then `notes_stop_take_locked` |
| `Ready`, `Sleep`, `Unwound` | the poll's end with `notes_wait_mask_end`, its sleep, its end by a caught note |
| `Dies` | `thread_die_pending`, in a sleep |
| `Take`, `Give`, `PutBack` | `notes_wait_on_queue` and `devnotes_read`, the copy to the program, `notes_wait_untake` |
| `Row` | `notes_disposition_reread` |
| `Owed` | `proc_job_stop_queued` |
| `Tail`, `HandlerTail` | `notes_deliver_tail` |
| `TailHandler` | the mask that `notes_row_handler_locked` reads, asked by `notes_stop_take_locked` before the handler is entered, and put in by `notes_handler_mask_enter` under the same hold of the queue's lock |
| `OwnMask`, `Block`, `HandlerReturns` | `SYS_NOTE_MASK` and `rt_sigprocmask`; any other sleep; `SYS_NOTED` and `rt_sigreturn` |

| Invariant | Obligation |
|---|---|
| `NoStopSleptOver` | with no look for others to come, no thread sleeps with the stop alone let in while it lies in the queue; one that lets the fatal note in as well is woken by that |
| `ReadyAnswers` | a poll that has not looked at its files yet has not ended the program |
| `OneStopForOneKey` | a key stops the job once, or its note is queued, in a hand, or the program's |

**Beneath the model:** the park, a `tty:cont` and the orphan rule; a note aimed at one
thread, which no other can take; a fatal note that is one no more because its row
changed, after which the change scans the queue afresh; a thread that has exited or that
an exec has doomed, whose mask nobody asks; and the return of a handler that asks for the
suspend's default, which looks for the fatal note first (`notes_dies_at_the_tail`).

**What it came from.** The first cure let the thread that leaves a stop commit the
death it was left for, so that no peer could take the fatal note away. A review ran the
kernel's own functions and found the cost: a poll with a ready file died instead of
answering, a job that was stopped could die before it was continued, and a handler that
came first was lost. `BUGGY_COMMIT` is that cure. The rule here decides nothing for
another thread and has every taker look instead.
