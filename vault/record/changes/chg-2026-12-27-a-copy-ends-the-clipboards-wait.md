---
id: chg-2026-12-27-a-copy-ends-the-clipboards-wait
type: chg
title: "What another Mac program copies ends the wait after a clipboard question that was given up"
date: 2026-12-27
arc: arc-mac-runner
commits: ["2b926cd03"]
touched:
  - sub-mac-app-line
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-27
---
After a question to the Mac's clipboard that nobody waited for any more the next one waited up to 10 s before it asked, so what a person had copied meanwhile came that much later. The wait looks at the pasteboard's change count now, from its first second on, in a process that asks for nothing else, and another count ends it.

A review (LLL, eight of P3) found what that alone would have done beside a program that copies all the time: each copy would have ended a wait after 1 s, and where macOS asks the person, that is a question each time. So each wait that a copy ends makes the next look later, up to 10 s, until a question is answered. It also found that a count that does not come held the question without an end, and that a slow one started a process every 1.4 s; the first has an end after 10 s, the second looks later each time.

Two of the eight were older than the change. A text that the app itself set while the last question stood did not end the wait at once. And counts that begin again, with a new server of macOS's pasteboard, were seen only by a question that stood for 2 s: a guest whose reads were given up after 1 s got no text, whatever was copied (seen by the review for 27 s).

That macOS asks nobody for the change count is derived from AppKit's header, which names the access to what the general pasteboard holds, and is not measured: no test here may read the person's own clipboard.

Seven tests are new, and 194 planted faults in the app's end of the clipboard are each caught, one of them by the compiler. Fifteen of them had only made a test stand for good. A test that holds its pasteboard for two minutes ends the run now and says which one it is.
