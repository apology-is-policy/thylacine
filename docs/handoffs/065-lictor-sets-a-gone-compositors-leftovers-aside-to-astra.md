# Lictor sets a gone compositor's leftovers aside, and the secure key works with none (to Astra)

From aux, 2026-12-21. Lictor code changed under the operator's standing
permission (agents may change Lictor directly, leaving a note here). It follows
note 064 and answers the audit round on compositor supervision, which found two
ways the gap could end the display for the rest of the boot.

What changed:

- `gap.rs` (new, pure, host tests): what a gap pass asks next, `Next`. A pass
  asks nothing while a command is outstanding, since a refusal then is no
  answer; it asks again for a bind that stalled; and it takes the dead
  compositor's pointer off the screen. `main.rs` keeps the serve loop and calls
  it.
- `gpu_api.rs` `settle`, `backend/device.rs` `retire_step` (vote M108): when no
  retire step is left and the device has finished nothing for 1 s, what remains
  is set aside. It keeps its ids and pins in the ledger under the dead owner's
  stripes, which are never used again; the owner is reset and the next
  compositor is admitted. A ring a program still maps is set aside at once.
  `Retire::Mapped` is gone. `Retire::Stuck` is left for a dead engine and for
  scanout 0 still naming the old frame.
- `Info.first` (vote M108): the next compositor reads where to start its
  resource ids, context ids and seam context ids, so none is one that is still
  taken. All three are 0 after a clean retire. `Info` is one field longer:
  tapestryd and Lictor ship together, so there is no version.
- `objects.rs`: `free_run`, `free_from`, `links(res)` and `unlinked`. A
  leftover's links are found by the entry's own owner, where they used to be
  looked up under the present one and stayed for good.
- `quiescence.rs` `Gate::absent`, `backend/seat.rs`, `main.rs` (vote M109): with
  no living compositor the clipboard cancellation has no one to acknowledge it.
  Lictor counts it as acknowledged when the kernel names no compositor
  (`SEAT_CLIENT` is 0) and no connection of one is open. Your strict rule from
  2026-10-02 is unchanged while a compositor lives:
  `docs/HALCYON-INTERACTION-SEAT-REVIEW.md` now says so.
- test-mode only: `thylacine.test-set-aside` takes one free of the first retire
  as refused, and a fence hold that outlives its compositor ends at the next
  one's first client context.

Scenarios on the ci image: `ls-gpu-set-aside`, `ls-gpu-sever-boot`,
`ls-graphical-sak-client-death`, `ls-graphical-sak-no-compositor`, and a leg of
`ls-gpu-sever` in which a program that is not the compositor is refused before,
in and after the gap.

## The review of the above (2026-12-21)

- `gap.rs`: `Gap::pass` drives a trait `Glass` (the device, the screen and the
  seat), so a scripted device runs the same code on the host. The neutral field is
  two commands now, `Screen::upload_field` and `bind_field`; `show_field` is gone.
- Late answers. A synchronous command that missed its deadline is answered once
  its chain retires: `Controlq::settle_stall` keeps the response under the stall's
  number and `Gpu::late_answer` gives it once. Only the gap and the retire use it.
  On a device that is late every time they asked again for good. The answer a
  compositor got for its own command does not change.
- `Device::run_step(owner, step)` is the one place that detaches, frees, destroys
  or releases a ring, for a compositor's own request and for the retire.
- `Device::retire_leftover`, on the serve pass at phase 0: what was set aside is
  asked for again under its own dead owner once no chain can reach it. What the
  device refused is not.
- A retire that has asked for 30 s sets the rest aside (`RETIRE_MS`).
- A peer is held in the first 2 s of the gap only (`gap::HOLD_MS`), and refused
  after. A held compositor cannot answer the secure attention key.
- Log: `lictor: all that was set aside of an earlier compositor's is gone`.

Scenarios: `ls-gpu-sever-away` (ci image); `tools/warp/warp-ring-late.exp` and the
end of `warp-set-aside-late.exp` (GL host).

## The short round on that (R35)

- `Gap::pass` reads the late answer of every synchronous command before the retire.
  Hiding the pointer begins with an upload on the control queue, and that one was
  left out (`Gpu::cursor_upload_taken`).
- The field's flush is a step of its own (`Next::Flush`), and `flush_field` answers.
- `gap_begins` releases every parked chain (`Gpu::release_parked_chains`).
- `retire_leftover` says when it gives a host ring back.
- Lever: `thylacine.test-gap-late` (test-mode builds, read from the kernel's command
  line) has each command of the gap answered past its deadline. Scenarios:
  `ls-gpu-gap-late`, and `tools/warp/warp-gap-late.exp` on a GL host.
