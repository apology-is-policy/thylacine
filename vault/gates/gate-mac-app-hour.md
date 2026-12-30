---
id: gate-mac-app-hour
type: gate
title: "The Mac app as a person uses it, for an hour"
proves: "With Thylacine.app from macrunner/bundle.sh with a guest for people, in a home of the test's own: the first run makes the system; its questions are answered with keys, each an event that the app's view is handed; the recovery phrase is on the screen, where it is read, and not in the console's log, neither as the table that the screen has nor as bare words; the owner's login starts Halcyon and its shell answers; the clipboard's file has what the Mac had at the start. Then, round after round for an hour: the shell answers; Go builds a program that has the round's number in it, after the last one was removed, and it says that number; nora writes a file; a page of the manual is there; a file crosses the shared folder from the Mac and answers cross it to the Mac; the clipboard's file holds what was written to it; Super+H is one more pane with a program in it, by the compositor's own layout; the window at another size is a screen of that size and then the old one again; Super+Shift+Q is that pane gone and the others there; and every tenth round DOSBox-X writes a file. Every answer of the shell came within a second. From the middle third to the last the app's memory, as macOS counts it, has not grown by more than 5 MB, a program of the guest's by more than 2 MB, threads, open files and the guest's processes by more than 2, and the helper, which has the guest's memory in it, and all that the guest's kernel has given out by more than a tenth and 20 MB. Quit ends all of it in order: exit 0, the guest powered off, no helper left; and the next start has the files."
blind-to: "What a person sees: pictures are kept (session, end) and nothing judges them but the text screen's reader. The menu, and every shortcut of macOS's that has a chord's keys: the script's events go to the view and AppKit never has them ([[gate-macrunner-headless]] has the way from NSApplication on). A key that is held. The person's keyboard, pointer, clipboard and keychain. Sound (--silent), OpenGL, the network. A Mac that sleeps, or closes the window. Growth in a run of fewer than 30 rounds: it is told and not judged. The app while the Mac's display is off or locked, where macOS shows no window and the app draws none: each round says which it was, and a run of 30 rounds or more fails without 30 that had the display on. The processes that hold the clipboard (--pasteboard) are not measured. How long a build or DOSBox-X takes: at most five minutes, and a build's time is kept. A leak in the guest that is smaller than what its caches take meanwhile, unless a program holds it."
invocation: "macrunner/app/test/hour.py <Thylacine.app> <new directory> [--minutes 60] [--rounds <n>] [--rest 60]; four minutes for three rounds, 62 for the hour; one guest; a window opens and does not take the focus"
created: 2026-12-27
updated: 2026-12-29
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

The first round types a word around the Mac's Caps Lock: a letter, a wait of 2.5 s, a letter and a figure, then one
with the lock off, and wants `AB1c`. The app goes by the lamp that the guest lights 2 s after it has pressed the
guest's key. A lamp that did not follow would make it press the key again, and the second letter would be small.

The app's `--home`, `--state-keys` and `--snarf-memory` keep it away from the person's systems, keychain and
clipboard. The figures are the kernel's (`proc_pid_rusage`: the footprint, the CPU time and how much of it in macOS's
kernel and on a fast core, the time its threads waited for a core, the instructions; `proc_pidinfo`: the page faults,
the Mach traps, and what each of the guest's processors has run for;
`/ctl/memory` and `/ctl/procs` in the guest). An
answer that takes more than a second is told with these figures from before and after it, the Mac's load, its
busiest programs, and the processor time of the person's own programs in the guest beside that of a round ago; the
run goes on and is red at its end. The kernel tells nobody of another's processor time, so what the helper used
beside those programs was the system's.

The guest keeps what was read: the kernel the files of the home, and each file server up to 128 MB. A round that
builds a program adds 2.4 MB to both. So 64 files of 2.4 MB are written and read before the first round, and from
then on what grows is a leak. An hour without such a filling went from 352 MB to 557 and was full only in its 45th
round. Programs that nobody runs are kept as well (128 images), but one
that is removed is let go.

A cache at its limit goes up and down: the file server lets go of whole pieces, a file's or up to 8 MB of a long one.
So what fills it has the length of what a round adds. And the last third is compared with the middle one twice, by the
figure in the middle and by the lowest, and only what is over its limit in both has grown. A leak lifts both.

## What it has and has not caught

- **The Mac's display (2026-12-27).** The first run of an hour was red, "the app grows": 37 MB in 37 rounds and 95
  MB in the 33 after them. The display had been off until the 38th. The app had drawn nothing until then, so more
  than half of that hour had proven nothing of a window. Rounds of the two kinds are not compared with each other
  now, and a display that is on is kept on.
- The same numbers with 1 MB more in each round were green for the app, whose limit was a tenth and 20 MB, like the
  helper's. Each thing has a limit of its own now.
- One answer in the 70 rounds of that first run took 4.3 s, where 0.02 is usual, and the helper took 4 s more of a
  processor in that round than in its neighbours. Nothing looked at it then; it is a red now. Its cause is not
  known. It did not come again in the 52 rounds of 2026-12-28, whose system lets the files of removed programs go.
- That hour of 2026-12-28 was red for "stratumd grows", 177 MB in its middle third and 211 in its last. It was the
  file server's cache on its way to its limit, not a leak: hence the file before the first round.
- With that file, 34 rounds on 2026-12-28 had the file server at 234.5 MB and 234.6, and the slowest of 513 answers
  took 0.14 s. The one red was the locked screen. The rule was narrower than that looks: it had only the middle
  figure of each third, and a cache that goes up and down a little differently (2.2 MB up, 9 back) can have those
  2.8 MB apart, where 2 are allowed. Hence the lowest beside it. On the rounds kept from both runs the two rules find the
  same planted leaks, from 0.2 MB a round in any one program.
- The hour of 2026-12-29, 51 rounds, was red for "stratumd grows" once more, 235.2 MB and 240.2, the lowest 230.5 and
  232.6. The caches had been filled with one file of 155 MB. While its pieces of 8 MB went out the server stood up to 8
  MB under its limit; they were gone after 40 rounds, and from then on it stood close to it, so the lowest figure rose
  without a leak. That there is none was looked at by itself: in 300 builds and in nine kinds of operations on files,
  a thousand of each and then again, nothing but the cache grew. Hence the files of 2.4 MB.
- The same hour had one answer of 2.4 s, in its second round, while a compiler took 2.9 of the Mac's processors; the
  48 rounds after the third had none over 1 s. The test said only the first thing that was wrong and kept this one to
  itself. It says all of them now. Nothing else may be built on the Mac while it runs.
- By today's rules the first hour, with 33 rounds that had the display on, is red for that answer alone. The one of
  2026-12-28 had the Mac's screen locked from its first round to its last, so it would have been red without the file
  server too. The test says at its start now that this is so.
- The first green hour is of 2026-12-29 (main 64ff793a9, the image for people): 53 rounds, all with the display on;
  799 answers, half of them within 0.023 s and none over 0.312; the app at 94.4 MB from the 16th round to the last, the
  helper 1324.5 MB in the middle third and 1329.8 in the last. The caches were filled before the first round, in 2.5 s
  as a whole, so what made one answer take 4.3 s at the time when they became full (above) did not happen there; it
  is still not known. And stratumd passes with its lowest figure 1.6 MB up where 2 are allowed, while the low points
  of its curve rise by about 0.1 MB a round from the 22nd on: not explained, and too slow for the rule.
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
- A stand-in for the app and its guest (not in the tree) has 21 faults, each red with its own reason: the phrase in
  the log, as words and as the table; a page that is not there; a program of the round before; the clipboard's first
  text; a chord that opens nothing or closes nothing; a size that does nothing; one late answer; a shell that stops;
  keys that are other letters; a Caps Lock that does nothing, or is lost after a letter; an extinction; an app that dies, and one whose guest is cut off at Quit; growth of
  the guest, and of one program alone; a file for the caches that is empty; 30 rounds with the display off. Such a
  cache as above has to stay green in it.
