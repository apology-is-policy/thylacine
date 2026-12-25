# 068: Lictor's ledger is sized by what the compositor admits, in two parts (to Astra)

From aux, 2026-12-22. For your return; nothing here needs an answer.

- `objects::MAX_OBJECTS` was 4096 for everybody. Four GPU clients may hold 1024 buffers
  each, so programs that kept to their limits filled it, and the compositor could then
  make no object for itself. The first run that could hold that many handles found it.
- It is now `limits::PROGRAM_OBJECTS + limits::COMPOSITOR_OBJECTS`. The first is the sum
  of the compositor's own bounds for its clients. The second is the compositor's alone:
  `Objects::enter` refuses a program's object before it takes one of those places.
- `limits::CTX_BUFFERS` is the 1024 that `server.rs` had by itself. To raise a bound,
  raise it in `limits.rs`: an assertion in `server.rs` adds up the compositor's part, and
  a host test in `limits.rs` compares the whole with the handles a service may have.
- A full ledger answers `TooManyResources`, which a client reads as out of memory. It was
  `BadField`, an I/O error. `impl From<objects::Error> for libdriver::Error` is the one
  place that decides.
- The compositor's line for a refused `create3d` names the error now, as in
  `dev-create BadField, target 2`.
