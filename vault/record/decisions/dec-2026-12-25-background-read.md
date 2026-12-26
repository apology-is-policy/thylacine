---
id: dec-2026-12-25-background-read
type: dec
title: "A job that reads the terminal from the background stops"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: [sub-kernel-pts, sub-kernel-ninep-dev9p, sub-kernel-notes, sub-ptyfs]
created: 2026-12-25
---
## Fork

`^Z` stops a program in the kernel, and its read of the terminal goes on waiting at ptyfs. The next line typed at the
shell goes to the stopped program. Nothing asks who is in the foreground when a program reads.

## Options

1. Wait for readiness, ask who is in the foreground, and read without waiting. No read that takes bytes waits at the
   server.
2. Take the read back when the program is stopped. Keys that come in one write with the `^Z` are still lost to it.
3. The server asks the kernel before it answers a waiting read. It needs a new call and a new answer, and every kind of
   stop has to announce itself.

## The call

The operator, 2026-12-25, three answers, each as recommended: 1; a new note `tty:ttin` that stops by default, with EIO for a
caller that ignores or masks it or whose group is orphaned; and ut's background jobs get the terminal as their input once this
holds.

Decided within it:

- The terminal's slave file answers readiness itself, as a socket's file does. A poll of it is true from then on.
- The wait ends when the program is continued, so that a reader resumed in the background stops at once.
- A program that reads its own notes gets the note and EIO. The kernel does not stop it, and nothing else would end a loop that
  reads again.
- The parent's wait reports a stop by 21, so that a shell can say why.

## Prior art

POSIX (SIGTTIN, EIO). Linux asks when a read starts, and a stop breaks a waiting read, which starts again. GNU Hurd, whose
terminal is a server too, breaks the client's call on a signal. Plan 9 has no job control.
