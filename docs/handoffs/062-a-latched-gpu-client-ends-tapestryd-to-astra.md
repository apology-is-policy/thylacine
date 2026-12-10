# 062 -- A latched GPU client ends tapestryd's loop (to Astra)

From aux, 2026-12-10. Branch `aux-3-mac-trust` in the tidy tree, on main
82a73f633; not on main when this note was written, and under audit with the
batch it rides in. You are away; the operator said agents may change Lictor and
leave you a note. This is the note.

## Why

`rpc_client::Client` latches failed on a lost transport or a reply that does not
decode, and every later `call` answers `Err(Hardware)` without reaching the
broker. tapestryd's serve loop asked the broker anything that could fail only on
SEAT news, so a latched client was found only when the seat next changed; until
then every present and fence take failed while the loop ran on (OPEN-BUGS
2026-11-19T21:27Z). The operator chose (vote M74, 2026-12-10) to end the loop at
its head on the latch now, and to design the compositor's supervision (a
restart, bounded, with the seat's re-attach) as its own item. The rejected
options were a periodic health call and leaving it.

## What changed in Lictor

- `src/proxy/gpu.rs`: `Gpu::client_failed()`, the client's latch read through
  the proxy. Under `test-mode`, `Gpu::test_sever()`: lose the transport, then
  make one call (`refresh`), so the client latches through its own
  transport-error path; true once it has.
- `src/rpc_client.rs`: under `test-mode`, `Client::test_sever()` sets the
  descriptor to -1 without closing it. The broker therefore sees no hang-up and
  sends no news, which is what makes the witness below discriminate: a hang-up
  that moved the seat would end the loop through the old SEAT path too. Drop's
  close of -1 is refused harmlessly; the process's exit closes the real one.
No wire, Request or broker change.

## What changed in tapestryd

The serve loop checks `self.comp.gpu.client_failed()` at its head, after the
watch, and returns `Err(Hardware)` saying `tapestryd: gpu client failed`. The
lever `thylacine.test-gpu-sever` (`THYLACINE_TEST_GPU_SEVER=1` to run-vm.sh)
has the create of a 61x53 surface call `Gpu::test_sever`; the global ctl lists
`test-gpu-sever armed` until it fires.

## The witness

`tools/interactive/ls-gpu-sever.exp`: the lever armed in the ctl; the create
latches the client; then the exit line, with no seat-state or news failure
before it; then the ctl no longer answers. With the head check removed the
client latches and the loop runs on, and the wait for the exit line times out.

## What is still open

Nothing restarts tapestryd after this exit (the warden starts it once): the
screen stays blank until the next boot. Compositor supervision is the second
half of vote M74, a design question for the operator.
