---
id: gate-mac-app-hour
type: gate
title: "The Mac app as a person uses it, for an hour"
proves: "With Thylacine.app from macrunner/bundle.sh with a guest for people, in a home of the test's own: the first run makes the system; its questions are answered with keys, each an event that the app's view is handed; the recovery phrase is on the screen, where it is read, and not in the console's log, neither as the table that the screen has nor as bare words; the owner's login starts Halcyon and its shell answers; the clipboard's file has what the Mac had at the start. Then, round after round for an hour: the shell answers; Go builds a program that has the round's number in it, after the last one was removed, and it says that number; nora writes a file; a page of the manual is there; a file crosses the shared folder from the Mac and answers cross it to the Mac; the clipboard's file holds what was written to it; Super+H is one more pane with a program in it, by the compositor's own layout; the window at another size is a screen of that size and then the old one again; Super+Shift+Q is that pane gone and the others there; and every tenth round DOSBox-X writes a file. Every answer of the shell came within a second. From the middle third to the last the app's memory, as macOS counts it, has not grown by more than 5 MB, a program of the guest's by more than 2 MB, threads, open files and the guest's processes by more than 2, and the helper, which has the guest's memory in it, and all that the guest's kernel has given out by more than a tenth and 20 MB. Quit ends all of it in order: exit 0, the guest powered off, no helper left; and the next start has the files."
blind-to: "What a person sees: pictures are kept (session, end) and nothing judges them but the text screen's reader. The menu, and every shortcut of macOS's that has a chord's keys: the script's events go to the view and AppKit never has them ([[gate-macrunner-headless]] has the way from NSApplication on). A key that is held. The person's keyboard, pointer, clipboard and keychain. Sound (--silent), OpenGL, the network. A Mac that sleeps, or closes the window. Growth in a run of fewer than 30 rounds: it is told and not judged. The app while the Mac's display is off or locked, where macOS shows no window and the app draws none: each round says which it was, and a run of 30 rounds or more fails without 30 that had the display on. The processes that hold the clipboard (--pasteboard) are not measured. How long a build or DOSBox-X takes: at most five minutes, and a build's time is kept. A leak in the guest that is smaller than what its caches take meanwhile, unless a program holds it."
invocation: "macrunner/app/test/hour.py <Thylacine.app> <new directory> [--minutes 60] [--rounds <n>] [--rest 60]; four minutes for three rounds, 62 for the hour; one guest; a window opens and does not take the focus"
created: 2026-12-27
updated: 2026-12-28
---
## Method

What is typed comes out of a pipe that the app reads (`--script`, [[sub-macrunner-app]]), each key down and up as
its own event. What the guest has to say comes back as a file in a folder shared by `--share`, written under another
name and renamed, so an answer needs the keyboard, the shell, the pool, `/mnt/mac` and the app's 9P server at once.
The time of an answer runs from the last Enter to the file.

The text screen is read without knowing its font. At the first prompt, which echoes, the test types the letters and
figures, compares the picture with the one from before, and has each cell's shape; it takes them back with
Backspace, and reads the first line of the screen with them: a key that is not its letter shows there. The size of
the grid and of a cell is in the console's log (`aurora: console up`).

What a chord or a new size did is asked of the compositor (`/dev/tapestry/layout`), not of a shell: the shell that
answers after a chord may be the one from before.

The app's `--home`, `--state-keys` and `--snarf-memory` keep it away from the person's systems, keychain and
clipboard. The figures are the kernel's (`proc_pid_rusage`: the footprint, the CPU time and how much of it on a fast
core, the time its threads waited for a core, the instructions; `/ctl/memory` and `/ctl/procs` in the guest). An
answer that takes more than a second is told with these figures from before and after it, the Mac's load and its
busiest programs, and the run goes on and is red at its end. The guest's figure has two caches in it, the login's
files (at most 128 MB) and the programs that nobody runs (128 images, two for each program), and a round that builds
a new program fills both. They were full after 45 rounds (2026-12-27: 6 MB a round, 4 from the 34th on, and 617 to
619 MB from the 46th to the 70th).

## What it has and has not caught

- **The Mac's display (2026-12-27).** The first run of an hour was red, "the app grows": 37 MB in 37 rounds and 95
  MB in the 33 after them. The display had been off until the 38th. The app had drawn nothing until then, so more
  than half of that hour had proven nothing of a window. Rounds of the two kinds are not compared with each other
  now, and a display that is on is kept on.
- The same numbers with 1 MB more in each round were green for the app, whose limit was a tenth and 20 MB, like the
  helper's. Each thing has a limit of its own now.
- One answer in the 70 rounds of that first run took 4.3 s, where 0.02 is usual, and the helper took 4 s more of a
  processor in that round than in its neighbours. Nothing looked at it then; it is a red now. Its cause is not
  known.
- No hour has been green yet (2026-12-28). By today's rules the first one, with 33 rounds that had the display on,
  is red for that answer alone. A second was stopped in its first round, for the Mac's screen was locked.
- Before its first whole run the test was wrong twice in reading the screen: it looked for the grid of cells in the
  middle of the picture, where aurora begins at the corner, so that letters had the shapes of others; and its table
  of keys had G and H in each other's places. It stops now where two letters have one shape, and reads a line that
  the system wrote with what it has learnt.
- A shell that did not answer the first command after the login: a login puts the saved tiles back, and what is
  typed meanwhile goes to a tile that nothing reads yet. The test types its first command until it is answered, at
  most twenty times, and so passes over that fault, which is open.
- Review MMM: the phrase check looked for bare words, where the screen has a table with numbers; a round was green
  with both chords dead and with a build that failed. Each step proves itself now.
- The first command of a round after DOSBox-X's was typed while DOSBox-X still had the keys, and went to it
  (2026-12-27). A program that opens a window has the keyboard until it ends, so it and what follows it are one line
  now.
- A limit of "ten times the median, or ten times 0.1 s" was a second whatever the median was, and it looked at the
  first answer of a round alone. It says a second now and is asked of every answer (review NNN).
- A stand-in for the app and its guest (not in the tree) has 18 faults, each red with its own reason: the phrase in
  the log, as words and as the table; a page that is not there; a program of the round before; the clipboard's first
  text; a chord that opens nothing or closes nothing; a size that does nothing; one late answer; a shell that stops;
  keys that are other letters; an extinction; an app that dies, and one whose guest is cut off at Quit; growth of
  the guest, and of one program alone; 30 rounds with the display off.
