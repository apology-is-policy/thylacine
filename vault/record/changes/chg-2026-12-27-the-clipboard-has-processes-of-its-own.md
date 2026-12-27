---
id: chg-2026-12-27-the-clipboard-has-processes-of-its-own
type: chg
title: "The Mac app uses the clipboard in two processes apart from itself"
date: 2026-12-27
arc: arc-mac-runner
commits: ["467f3bb85"]
touched:
  - sub-mac-app-line
  - sub-macrunner-app
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-27
---
`/mnt/mac/snarf` read the Mac's clipboard on the thread that answers a session. AppKit has one pasteboard object for a process and no lock in it. Two sessions that read at the same moment ended the app, and the running machine with it. So did a Copy in one of the app's own alerts beside a guest that read, since AppKit uses the same object on the main thread, and so did one byte that a Mac program offered under `public.utf16-external-plain-text`.

A read could also stand until a person had answered macOS, or until a Mac program brought what it had promised, and nothing else of that session's `/mnt/mac` was answered meanwhile. Where the person said no the guest got an empty text.

Two designs came before this one and neither landed. A thread for each question brought the race of two sessions into one. One thread for all calls left AppKit's own use beside it, and the byte that ends whoever reads it. No lock inside the app can help against either.

Now the app's program starts itself twice, once for reads and once for sets, with a socket as the standard input, and only those two touch the pasteboard. What ends one is an errno for the guest. The read's reply comes with the answer, and the session goes on until then.

Two processes brought two things that one does not see. What one sets, the other sees up to 2 ms later: 175 of 40,000 reads right after a set had the text from before. The change count is late together with the text, so a read waits for the count of the last set. And a copy is several steps, so a read between them looks again for a moment before it says that there is no text. Both came out because planted faults turned tests red that had nothing to do with them.

Review EEE (2026-12-27) found nothing worse than P3, and nine of those. Each is cured:
- Beside 20 and more programs that set all the time, a read could come back empty after two seconds. It is EIO now.
- A promise that is not kept was waited for twice, 240 s. One wait is the end.
- A guest that asked and took it back in a loop started 500 programs a second, and one that read in a loop could have put macOS's question to the person again and again. A question that is taken back has 300 ms to be answered before its process is ended, and a refusal is remembered with its change count.
- A set that stood, stood for ever, and all behind it. It has 10 s, and those behind it share them.
- A set that was lost was answered as one that was made. The open for writing is refused when the app cannot set, and the clunk of a set that failed is an errno.
- The two ends told each other apart by the app's version, which a release does not change. A digest of the two source files takes its place.
- The processes could get descriptors of the app's that were on their way to being marked, 26 of 4.5 million in a trial, and the signals that the app holds back. The app starts them with `posix_spawn` itself, with its socket and nothing else.
- Six planted faults were not seen, and two tests took an empty text for right. The tests see them now.
- What had ended a process was still left alone after the counts of changes had begun again.

Review FFF (2026-12-27) looked at those cures: seven of P3, and each is cured.
- A promise that took a second or longer was EIO at the moment its text was there. The bound is a minute now.
- A refusal that nobody had made was remembered. Only one that took as long as a person needs is.
- Three tests could be red without a fault on a slow Mac. They wait for what they want to see now.
- A guest in a loop still started programs, and still had macOS ask. After a question that was given up the next one waits, 1 s and up to 10 s, until one is answered.
- The sets of one session did not share the 10 s of a set that stands, and an open for writing waited behind them. For a second after such a set, or a failed start, who asks is refused at once.
- The 300 ms for a question that was taken back were anything from none to more than two seconds. They run from the first moment that nobody wants it.
- Sentences that said more than the code does.

Review HHH (2026-12-27) looked at the cures of FFF: four of P3, one of them seen by the author at the same time, and each is cured.
- The pause after questions that were given up held a session up that had set a text itself and read it back, 7.7 s. A text that the app sets ends the pause, and one long ago does not count.
- A pasteboard without a text that others change every 27 to 106 ms held the one reading thread for as long as that went on. It has two seconds and eight copies now, and the answer is EIO.
- An answer without a text beside a set was asked for again for two seconds from the question on, so not at all after a person had been asked, and an empty text was taken for none. The time runs from the first such answer, and the process says whether a text was offered.
- Three tests could be red without a fault when a thread came late. The process says now that a person has said no, where the app had measured it.
Still so: the pause does not end when another Mac program copies something, 10 s at most.
