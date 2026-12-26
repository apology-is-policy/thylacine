# A server's answers are always read

Status: DRAFT (2026-12-23). The model is checked (`specs/srv_drain.tla`); the code and seven kernel tests are written on
the branch `srv-drain` and compile; two audit rounds have read it (all findings taken; the second found no fault in the
kernel, but one test that was wrong and a check without a witness); nothing has booted. Finding
(hd) in the bug list. To land after B-3k (9P client, poll pump, srvconn: I-9, I-29).

## 1. The fault

A 9P service writes its answers into a ring of 2 x msize (64 KiB by default). `srvconn_server_send_blocking` waits
without a limit when the ring is full, because "the kernel client is the guaranteed s2c drainer". It is not. The kernel's
9P client has no reader of its own: whoever waits for an answer reads for all. When nobody waits, nobody reads.

ptyfs and corvus answer from the one thread that serves everybody. Once one connection's ring is full and unread, that
thread stands still, and with it every other connection: terminals, or logins.

Ways to leave answers unread, found by reading:

1. **A Loom ring whose owner submits and never enters again.** Up to 4,096 operations a ring, and several rings; an
   answer to a read is at least 11 bytes, so 64 KiB are full with about 6,000 of the smallest.
2. **Threads that are killed inside a call.** Death sends a Tflush and leaves; the request's own answer and the Rflush find
   nobody. (A caught note is no such way: that call waits for the flush's answer.) If the process ends, the closer's
   Tclunks usually read what is left, but not where another process keeps the same open files and the connection, and is
   idle.
3. **Threads that are stopped inside a read** (job control, a debugger), on a session that others share and leave idle.
   Two answers of a whole msize fill the ring, so three such threads are enough. The same goes for the second way.
4. Whatever is added later. A list of ways is the wrong thing to maintain.

An ordinary call cannot do it alone: its caller reads until its own answer comes. A session that has died hangs up its
connection, which ends the server's wait (`client_mark_dead_locked`). netd is not affected: it never waits in a write
(NET-DESIGN 3.6), and that stays right.

Not shown yet on a machine. The first step is a test that fails.

## 2. The rule

**While a server waits for room in a connection that the kernel's client reads, somebody reads it.**

The server's wait is the one moment that matters, so that is where the cure sits, and not at the reasons why nobody
reads. In a healthy session it costs nothing: a ring that is never full never asks.

## 3. The mechanism

The kernel has a thread that reads for clients whose caller sleeps in poll(2) (`dev9p_poll_pump_main`). It takes the
reader's role only when it is free, reads only what is there, never sleeps in a read and keeps half a frame with the
client (`p9_client_reader_pump_ready`). It gets a third reason to read for a client, beside an arm and a snapshot.

- **A grace of 1 ms.** The server's wait for room begins as today, with a reader at work given its time. Only then does it
  ask. A bulk reader that is slower than its server fills the ring in ordinary work, and must not pay for this.
- `struct srvconn_chan` gets `bool starved`. After the grace the server sets it, in the ring's lock and only if the ring is
  still full, adds to a global count of such connections, and rings a bell.
- **The mark falls with the last byte read**, by whomever, or with the connection. So it stands only over bytes, and one
  grace buys a whole ring. (The draft let it fall when the server's write ended. Then every further small answer cost
  another grace, and a ring that is never entered slowed the service down for all where it had stopped it before. The audit
  found this.)
- **The bell** is a function that the poll layer gives to srvconn.c at boot, so srvconn.c knows nothing of who listens. It
  is the thread's existing kick: it moves the generation that the thread read at the top of its pass and compares before
  it sleeps. (The draft had a global waiter list here; the generation does the same without one.)
- The thread collects, beside the clients with an arm or a snapshot, each attached session whose transport says "the
  server waits for a reader" (a new, optional `p9_transport_ops` call that reads the mark). They come from the registry
  of `/ctl/9p-sessions`, under its lock, each with a reference that is only taken while the count is above zero. With the
  global count at 0, which is nearly always, it does not look at all.
- From there nothing is new: pump, and with nothing to read hook the role or the readiness and park.
- Only a connection that the kernel's client has taken asks. A byte connection's reader is a program, and nobody can read
  in its place.

**No lost wakeup (I-9).** The server marks, then rings. The thread reads the generation, then looks. If it looked before
the mark was there, the bell came after its reading of the generation, and its park returns at once. The server's own
sleep re-checks for room under its Rendez's lock as it does today.

**When the thread lets go.** It holds a reference on the session from its look to the end of its pass, the park included. If
it parked over a ring that it has emptied and the server had nothing more to write, no byte would ever wake it, and the
session would outlive its last user: its server would never see the connection close. So it asks, once its hook is in
place, whether the mark still stands, and goes round instead of parking if not. The order matters: asked before the hook,
a caller can empty the ring and leave in between. The model found both (`srv_drain_buggy_parks_over_empty.cfg`,
`srv_drain_buggy_checks_first.cfg`). Whoever empties the ring after the hook holds the reader's role, and its release wakes
the thread.

**Lock order.** The transport's call takes no lock and is made under the registry's. A reference is never dropped to zero
there. The bell is rung with no lock held but the writer's role, which is none.

**Loom (I-29, I-30).** Completions already run on whatever thread reads, this one included, whenever a poll arm is out on
the same session. The completion queue's room is reserved at submission. So a ring that is never entered gets the
completions whose answers had to make room; at most one ring's worth of the last answers stays unread until somebody
waits, as before this change.

**Resources (I-32).** One pass reads one frame for each client, so no session starves the others. It is not charged to anybody, as
the reading for polls is not today. In a session whose server keeps to 9P it is bounded by the requests that were
submitted. A server that sends answers nobody asked for on a known tag can keep the thread reading as long as it writes
(the client counts and drops them); it could do so before through any poll on one of its files, and it needs the right to
post a service.

## 4. What was not chosen

- **A: the thread also collects the clients of Loom operations nobody waits for.** Covers the first way only. It would
  also wake the thread for each answer of every ring that is not entered.
- **B: the server's own blocked write pumps the client.** srvconn.c would call up into the 9P client, and the server's
  thread would run other programs' completions.
- **C: a reader thread for each session**, as Linux's 9P client has one. It ends the class too, but every answer then costs
  two more context switches; the elected reader was chosen to avoid them (ARCH 21.10).
- **D: every service answers without waiting**, as netd does. Right where a client is a stranger's program; for services
  whose only client is the kernel it is the same cure in six copies.

## 5. Open points

1. **Is the grace right?** To be measured at the first boot: how often a server asks, in a boot and in a large read. It
   should be never.
2. Pipes as transport (`SYS_ATTACH_9P`): there the server is a program behind a pipe with one client. It harms only itself.
   Left out; to be said in the reference.
3. Two threads that write to one connection: the second waits for the writer's role, not for room. The first one's mark
   covers both.

## 6. How it is shown

- The model `specs/srv_drain.tla` (`specs/check-srv-drain.sh`): a server that fills, marks, rings and sleeps; the thread;
  callers that come, are killed, and hand the reader's role on; asynchronous requests; frames in two halves; the session's
  references. Clean: a server that waits for room goes on, a marked ring is read to its end, and a session nobody uses is
  torn down. Nine faults, each seen: nobody drains (today's kernel); the bell before the mark; the look before the
  generation; the mark taken down by the thread at its look; a held role that is not hooked; the mark that falls with the
  server's write; the park over an empty ring; the check before the hook; a reference taken on a session that is going.
- Kernel tests (`9p_srvconn_transport.*`): reads nobody waits for; reads whose callers were killed; a ring that is
  emptied half-way through an answer, where the mark has to stand until the last byte and the session has to be let go;
  12,000 small answers cost no more marks than rings; a server that asks while somebody holds the reader's role; a
  session closed while its server is held up, twenty times at different answers; a byte connection never asks. Nine
  planted faults are to be seen by them, the first of them the kernel without the look.
- On the machine: a program that submits to ptyfs and never enters, and a terminal that must still answer.
