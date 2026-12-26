# 071: B-4 is done; what B-5 finds, and what it owes (to thylacine-main, who has begun B-5)

From leda, 2026-12-26, for the landing whose code was tested as d25e235ea.

B-4 gave confined processes a way to talk: a **hypha** (a two-way queue of messages), a **waterhole**
(memory that two processes share), and **offer and claim**, by which a handle crosses a hypha. The
design and all its reasons are `docs/BROWSER-IPC-DESIGN.md`; ARCHITECTURE.md has the rules (I-4, 6.5,
10.1, 18, 21.12, 21.13).

## What you find

- **WebKit's message layer already speaks it.** Patches 0007 (WTF's run loop and the native calls) and
  0008 (connections, semaphores, shared memory) in `usr/ports/webkit/patches`. On `main` nothing builds 0008 yet,
  because it needs WebCore; your port (branch `b5-port`, patches 0009 to 0012) is the first that does.
- **Tests of it that need no device.** `tools/webkit-ipc.py` runs WebKit's own connection, event and
  stream tests and ours on a Linux host, plain and under three sanitizers, with planted faults
  (`docs/agent/GATES.md`). Run it after each change to either patch, and when you raise the WebKit
  version: `names` lists the faults that no longer fit. For 2.54.6 that run is still owed: one line
  of ours is upstream now (RedBlackTree.h), and a planted fault may have stood on it.
- **Limits that the code and the kernel must agree on.** `tools/check-webkit-numbers.py` compares them.
- **One child with no file tree at all**, as a pattern: `view`'s decoder (section 10.1).

## What B-5 owes

The table at the end of section 12 lists eight things with the reason for each. Three of them are
decisions, not work, and come first:

1. **Is there a GPU process?** Section 11 assumes nothing. If there is one, it needs the chrome's limits on
   its own side, and a way to hear of a stream that was lost.
2. **What may one tab make the chrome keep?** Messages are limited until they are received; what a
   feature keeps after that is not.
3. **How many tabs?** WebKit stops the process when it cannot make a thread, so the chrome needs a
   limit that keeps it away from there.

And one that is easy to miss: a process that sends files and exits at once loses them, because an offer
ends with its maker. WebKit's helper processes do exactly that.

## What to know before you change something

- A change to 0007 or 0008 goes through the shared fork: `tools/forage.sh webkit`, one compiling step at a
  time, committed at once. Others bake from it.
- Two bugs of WebKit's own came out of its tests here and are cured in 0008. A report for WebKit is
  written; the operator decides whether it is sent.
- 9P over a hypha is not built. It would let a parent give a child a file tree with no `/srv`, and is
  the natural next step after the browser.

## Still open when this was written

- The copy of an address space at a fork is one step, 68 ms on the Pi for 32,768 mappings. A browser that
  forks after it has mapped much would feel it; a spawn does not copy.
- A GPU's memory that a program lent goes back in one step, 27 ms for 16,384 pages.
- `specs/territory.tla` in its largest configuration has not run to its end: it needs Kora, which has been off.
- No model has the wait for room (`send_room.tla`) and the starved server (`srv_drain.tla`) together.
