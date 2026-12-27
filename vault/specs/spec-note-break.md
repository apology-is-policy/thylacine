---
id: spec-note-break
type: spec
title: "note_break.tla"
models: [sub-kernel-notes]
pins: []
cfgs:
  - "note_break.cfg -- clean: one cancellation point whose wait nothing but a note ends, two other notes; TypeOK + HandlerWaits + PlainWaits + OnlyIfCancelled, and Ends (whoever is cancelled does not wait for ever)"
  - "note_break_data.cfg -- clean: what the call waits for may come too, the same properties"
  - "note_break_buggy_ncont.cfg -- buggy: Ends violated (the handler only goes on, as before NINTR)"
  - "note_break_buggy_forgotten.cfg -- buggy: Ends violated (another handler's delivery drops the promise)"
  - "note_break_buggy_reissued.cfg -- buggy: Ends violated (a call that must not wait is issued again for another note)"
  - "note_break_buggy_spent.cfg -- buggy: HandlerWaits violated (another handler's own call uses the promise)"
  - "note_break_buggy_not_cleared.cfg -- buggy: PlainWaits violated (the library leaves the promise up behind its call)"
gate: "Re-run specs/check-note-break.sh for any change to Thread.note_break, notes_break_enter, notes_noted_break, notes_noted_restore, notes_handler_mask_enter, thread_wait_breaks or notes_call_unwound_eintr, or to the C library's cancellation point."
created: 2026-12-26
updated: 2026-12-26
---
## Abstraction

One thread goes once through one cancellation point and then makes one plain call. Another thread
sets the flag and posts the note; up to two notes of another kind come at any time, and their
handler makes one call of its own. A note is delivered at any EL0 instruction, one handler at a
time. Both rows restart their calls. One action is one step in EL0, one call's entry, or its tail.

The kernel's look and its sleep are one step: that no wake is lost between them is
[[spec-scheduler]]'s and [[spec-tsleep]]'s. Not in the model: which calls a caught note may end, a thread with
cancelling switched off, and a fork from inside a handler. The library's actions say what it has to
do; the kernel's half is [[sub-kernel-notes]].

Weak fairness holds for the thread, its handlers, a delivery and the post behind the flag. The
other notes, the data and the cancellation itself owe nothing.
