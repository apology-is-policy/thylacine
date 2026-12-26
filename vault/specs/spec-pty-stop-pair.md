---
id: spec-pty-stop-pair
type: spec
title: "pty_stop_pair.tla"
models: [sub-kernel-jobctl, sub-kernel-notes]
pins: [inv-i20]
cfgs:
  - "pty_stop_pair.cfg -- clean, 2 threads, 3 posts, 2 continues: TypeOK + NoStaleStop + NoStopLost + SuspendFirst + NoStopSleptOver (134310 distinct, 656080 generated)"
  - "pty_stop_pair_buggy_one_mark.cfg -- a post of either note marks both: NoStaleStop violated"
  - "pty_stop_pair_buggy_first.cfg -- of the notes taken, the first alone is asked for its mark: NoStopLost violated"
  - "pty_stop_pair_buggy_last.cfg -- the last alone is asked: SuspendFirst violated"
  - "pty_stop_pair_reach_both.cfg -- red on purpose: both taken at once, neither overtaken"
  - "pty_stop_pair_reach_half.cfg -- red on purpose: both taken at once, and a continue has overtaken one"
gate: "any change to who sets or clears susp_stop_armed, to proc_job_stop_self or proc_job_stop_queued, or to what notes_stop_take_locked takes; specs/check-pty.sh runs every pty cfg, pins the clean counts and judges each red one by the property it violates"
created: 2026-12-26
updated: 2026-12-26
---
## Abstraction

One Proc with two threads and the two notes that stop a job, `tty:susp` and `tty:ttin`.
One mask bit holds both, and each has a row: the default, or a handler. A note is posted
three times at most and a continue comes twice at most. What a thread's mask lets in it
takes in one step and applies in another, so a post or a continue may come between; a
handler may ask for its note's default, and a row that goes back to the default lets a
queued note out. The mark of a note says that no continue has come since its post.

[[spec-pty-stop-post]] has the poster's race with a mask that opens, and
[[spec-pty-stop-left]] a fatal note beside a stop; each has one stop note.

## Action-site map

| Action | Site |
|---|---|
| `Post` | `job_stop_cb`; the mark, `notes_arm_susp_stop_locked` in `notes_post` |
| `Cont` | `proc_job_resume_one_locked` |
| `Look` | `notes_stop_take_locked`, from the tail and from `notes_wait_mask_begin`; the delivery to a handler |
| `Apply` | `proc_job_stop_self` |
| `ToDefault` | `notes_disposition_reread`, `proc_job_stop_queued` |
| `Noted` | `SYS_NOTED`: `notes_noted_restore`, `notes_noted_default` |
| `SetMask`, `Sleep`, `Wake` | a mask of the thread's own or a call's; any sleep; its end, through the tail |

| Invariant | Obligation |
|---|---|
| `NoStaleStop` | a stop carries the name of a note that no continue has overtaken |
| `NoStopLost` | a note that was not overtaken and was taken for its default has stopped the job, or its taker is about to |
| `SuspendFirst` | where both were taken and neither was overtaken, the stop is the suspend's |
| `NoStopSleptOver` | no thread sleeps with a default stop let in and queued |

**Beneath the model:** the park; the orphan rule; a row that ignores; a wait for notes that
takes a stop note for the program.

**What it came from.** The freshness guard was one flag, written when `tty:susp` was the
only stop note. A review of the join with `tty:ttin` ran the kernel's own functions: a
suspend that a continue had taken back was applied when a read from the background was
posted for a handler. `BUGGY_ONE_MARK` is that flag. `BUGGY_FIRST` and `BUGGY_LAST` are what
two of the three places that let stops out would do with a mark for each and one name to
ask for.
