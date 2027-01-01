---
id: sub-boosty
type: sub
title: "Boosty's window -- the browser itself: tabs and an address line over WebKit's C interface, painted into one picture that a tile or a sheet of paper takes"
parent: moc-userspace-tools
code:
  - usr/boosty/config.h
  - usr/boosty/main.cpp
  - usr/boosty/Window.h
  - usr/boosty/Window.cpp
  - usr/boosty/Tab.h
  - usr/boosty/Tab.cpp
  - usr/boosty/Address.h
  - usr/boosty/Address.cpp
  - usr/boosty/LineEdit.h
  - usr/boosty/LineEdit.cpp
  - usr/boosty/Ink.h
  - usr/boosty/Ink.cpp
  - usr/boosty/Colors.h
  - usr/boosty/Colors.cpp
  - usr/boosty/Keys.h
  - usr/boosty/Keys.cpp
  - usr/boosty/Sheet.h
  - usr/boosty/Sheet.cpp
  - usr/boosty/Menu.h
  - usr/boosty/Menu.cpp
  - usr/boosty/Finder.h
  - usr/boosty/Finder.cpp
  - usr/boosty/Downloads.h
  - usr/boosty/Downloads.cpp
  - usr/boosty/Chooser.h
  - usr/boosty/Chooser.cpp
  - usr/boosty/Clipboard.h
  - usr/boosty/Clipboard.cpp
  - usr/boosty/Screen.h
  - usr/boosty/TileScreen.cpp
  - usr/boosty/PaperScreen.cpp
  - usr/boosty/TileTest.cpp
  - usr/ports/webkit/tests/linux/window.html
  - usr/ports/webkit/tests/linux/second.html
  - usr/ports/webkit/tests/linux/forged.html
  - usr/ports/webkit/tests/linux/windowtest.sh
  - usr/ports/webkit/tests/linux/windowserve.py
  - usr/ports/webkit/tests/linux/windowplant.py
  - usr/ports/webkit/tests/linux/windowplanted.sh
  - tools/interactive/ls-halcyon-boosty.exp
  - tools/interactive/tile-look.py
audit: hard
guarded-by: []
validated-by: [prose]
locks: []
hazards: []
abis: []
design: [docs/BROWSER-CHROME-DESIGN.md]
created: 2026-12-26
updated: 2027-01-01
---

## Purpose

`boosty` is the browser that a user sees: a line of tabs, an address line and the page of the open tab, in one tile of Halcyon. The engine is WebKit
([[sub-webkit]]); this program is its client through the C interface and holds everything that is not a page. It is compiled inside WebKit's own build
(`Tools/Boosty/CMakeLists.txt` of the series takes the directory as `BOOSTY_DIR`), because all engine libraries are static and one program plays all roles:
as `WebKitWebProcess` or `WebKitNetworkProcess` in `argv[0]` it is a page's or the network's process and never opens a window, and under the name
`pagepaint` it is the program that paints a page without one, which the engine's tests use: they try the program that a user has.

## Contract

- `boosty [--private] [--] [ADDRESS...]` (`/webkit/bin/boosty`, a link to `/webkit/boosty`) opens one tab per address up to 100 tabs, subject to process availability. Without an address
  the empty tab has the address field in focus. Exit status is 0 after the window closes, 1 if it cannot open and 2 for a wrong option.
  Closing the last tab as a user ends the window. A page closing itself leaves the last tab open.
- After dispatching the two child roles and `pagepaint`, `main` sets the program for both engine roles before creating the context.
  A path in `argv[0]` is used as supplied. A bare name selects `/webkit/boosty`, the installed program. Leaving the path unset
  would select the launcher's `/webkit/webkit`, which the image does not install.
- `--private` calls `keepNothing` before the first store lookup and skips the profile lock. When an ordinary launch finds the
  lock held it reports this on the terminal. In both cases website data is kept only for the session.
- `destinationFor` accepts HTTP, HTTPS, file addresses and `about:blank`. It reports an unsupported scheme to the user.
  Paths beginning with `/` or `~/` and the word `~` name local files. For a single word without a scheme, the host part
  must contain a dot or colon, be `localhost` or be followed by a slash. A decimal such as `3.14` is search text.
  The default is HTTPS, or HTTP for local addresses (`isLocal`). No name lookup decides whether text is an address.
- `searchFor` uses the user's `search ADDRESS` in `~/lib/boosty`. The address must use HTTPS or local HTTP and contain
  exactly one `%s` after the host. It escapes all bytes of the words except ASCII letters, digits and `-._~`.
  Without a configured engine the window displays instructions and sends nothing.
- `Window::handleShortcut` takes the window's keys before the page, once per press. F6 toggles editing. Shift reverses
  Ctrl+Tab and leaves Ctrl+PageUp and Ctrl+PageDown unchanged. In the field Escape dismisses the notice and ends editing.
  An active drag, menu, question or finder can consume Escape first. Otherwise Escape stops a load when `Tab::canStop` holds or can reach the page.
- Who was told that a key or a button went down is told of its repeats and that it goes up, and nobody else (`Window::m_held`, `m_pressedTab`). The display
  names a key's character only for the press, so the window keeps it for the release. A page that loses the input is told that all goes up (`settleInput`); a
  button goes up outside of the page, so that it is no click. "Who" is a tab and the page in it (`Tab::pagesSoFar`): the next page of the same tab hears
  nothing of what the one before it saw go down.
- `Tab::takesInput` requires a page and excludes a pending user address, a history step, a sleeping page, a question box and a displayed error. A reload
  can leave the page interactive. The wheel can move a visible page. A new click additionally requires the page's own
  picture on screen (`Tab::takesClicks`). A key can reach the new page before then.
- `Tab::Wanted` distinguishes an address, a history step and a reload. A lost address or history step can be retried
  (`Tab::wasLost`, `Tab::beginAgain`). After the fourth and fifth losses Boosty ends the old process before retrying.
  The sixth produces an error. A process blocking an awaited request can also be ended if it stops answering
  (`WKPageStandsInTheWay`, `WKPageDoesNotAnswer`). The tab checks every second while waiting (`m_askTimer`, `WKPageAskForAnswer`).
  A process that has shown nothing yet is no page that is silent: it may take as long to begin as it needs (`WebPageProxy::needsAnswer`).
  A page that does not answer while nobody wants to leave is left alone, and a notice says that Ctrl+R ends it.
- A reload (`Tab::isReloading`) can leave the page in control of the keys and clicks. If the page moves on,
  the tab drops the cancelled reload.
- What ended a load is said by the engine, not guessed: "cancelled" is the word of the page that is there, and a site that ends its own load has another one
  (`kWKErrorCodeThylacineEndedItself`), which is a trouble and costs the page that is there nothing. Of a site that ends its load in the process of its own page that is there nobody can tell the two apart: it loses that page's process at the fourth time.
- Outside an edit the line shows the committed address or the last address of an ended page. A user destination
  (`Tab::isAsked`) takes precedence even after a load error. It is wholly dimmed and has no connection mark.
  For `about:blank`, `Tab::setMaker` takes the engine's answer at opening (`WKNavigationActionCopyOriginOfSource`) and again at commit
  (`WKPageCopyOriginOfPage`). Both name a website only if the browser sent the reporting process there. A file gives `a local page` only if
  the browser gave that process a local place. For a website the line takes the registered site from `shownAddress` and prefixes
  `http://` for HTTP. An opened tab with no known maker says `another page` even if no commit follows.
  The browser checks the maker's registered site. The scheme and the host below it are the reporting process's word, so a missing `http://` is no proof of a secure connection.
  At commit only the tab's own request for a blank address without an opener throughout the load (`WKPageIsBlankWithoutOpener`)
  can omit the label. Every other unknown maker reads `another page`. The tab's original opener still guides selection on close.
  Reload and Back or Forward preserve the omission only for an entry that earned it at commit, with the same opener check on each return.
  A tab that moves to another process is out of its opener's hands once the page that was left is closed, so a blank page that its user asks for there has no label
  (`blank-asked-far`). An opener without a name of its own, such as a sandboxed page, reads `another page` (`blank-asked-box`).
  After commit the old picture stays up to 300 ms, then the ground is shown until the new page paints (`m_awaitsPicture`, `m_isCovered`). When the display wants that place painted
  in the meantime, it gets the ground (`pictureWasDamaged`).
- `tabAsksToClose` preserves an edit or a pending user destination in the replacement tab unless the user requested closure. A tab opened by a page
  leaves the address field alone. Closing it while it is current selects its opener if still present (`Window::closeTab`).
- Each key or button press delivered to a page allows one opening (`takeLeaveToOpen`). At 80 tabs in total,
  including the user's tabs, `mostTabsForPages` stops both page openings and background links. The user can open
  the remaining twenty tabs directly if process capacity permits.
- A user who only looks at the address in the field sees it from its beginning, without a name or a password, and a mark where it is cut (`m_isUntouched`).
- Patch 0019 reports “Waiting for a connection.” through `WKPageSetConnectionWaitCallback`
  after a top-level request spends half a second in the queue. A retry restarts the timer.
  Cancellation stops it. The browser checks that the navigation still belongs
  to the process before notifying the tab. The tab clears the callback before giving up its page.
- A notice (`noticeRect`) crosses the upper border of the page. A page cannot cross that border. Both Boosty and the
  page can draw wholly inside the page area. `Window::paintPage` draws the heading and explanation for `Tab::Trouble`
  there. `wordsOf` chooses the browser's words for a load error. Transient notices expire as their condition clears (`TabClient::Until`).
- For a loaded website the registered part of the host is in full ink (`shownAddress`, `Window::paintAddress`). A name before an `@` is omitted.
  A name with letters that can be taken for others is shown in Punycode by the engine's rule (`WTF::URLHelpers::userVisibleURL`), which lets other mixtures of
  scripts pass. Longer than 4096 characters nothing is shown, and a name that would be cut by that is not shown at all.
- A page's title is one line without control characters, line separators and signs that turn the writing direction (`oneLine`), and 1000 characters at most;
  in an address and a file's name a stand-in shows where such a sign was. What a tab shows is made once for each change (`Tab::describe`).
- `Ink` selects IBM Plex Sans with a generic sans-serif fallback. `Colors` starts with built-in defaults, takes roles from
  `HALCYON_PALETTE` (`role=RRGGBB` lines) and derives additional colours by blending them.
- **Tabs behind give way.** Several tabs may share a process. Above 24 processes of
  pages (`mostProcesses`), or while less than an eighth is left of what the user's programs or the machine may use (`WKContextIsMemoryShort`), first the pages go that the
  engine keeps for the way back, then the tab that was not seen for the longest time falls asleep: its process ends, its name and address stay, and it is loaded again when
  it is shown, with the words in its forms and the place in the page (`Window::makeRoom`, `Tab::fallAsleep`, `Tab::wake`). While memory stays short one more goes each second.
  Never one that is in front, plays sound, has a question open, that its user has written or dropped something into, that holds a file its user chose, that was the answer to a form,
  shares its process with another tab, or has no address of `http`, `https` or `file` (`Tab::maySleep`, `Window::nextToSleep`): nobody could bring back all of it.
  Selecting from a page list counts as an edit. So do keys sent to the page, including Up, Down, Tab and Space.
  `Window::sendKey` checks each down event with its current modifiers, including repeats after Control goes up.
  Exceptions are Page Up, Page Down, Home, End, Left, Right, Escape, function and modifier keys, copy and select all.
  The port reports an editable hit for a context menu but gives the window no such result on an ordinary
  left press. That press alone does not protect a tab from sleep. Canceling a list leaves the record alone.
  A page that is being loaded is spared for 30 s after it came or was last seen, so one whose server never comes to an end has no better place than others. When nobody can sleep it is asked again every 5 s,
  6 more processes are allowed (`spareProcesses`), and then no other tab.
  Workers that cannot run beside a page of their site have processes that no tab stands for: the engine makes four at most, each with a quarter of a page's memory
  (`WebProcessPool::hasPlaceForWorkers`), and `WKContextCountPageProcesses` leaves them out.
- **A page's question hangs from the address line and belongs to its tab** (`Sheet`): `alert`, `confirm`, `prompt`, leaving a page that asks for it, sending a form again, name and password, a
  file that comes and a file that a page wants. The heading is the browser's and names the page by what the browser itself knows of it,
  a frame with both names: "ads.example, in a page of bank.com, says" (`Tab::nameOf`). While it stands that page gets no
  key and no click, and the browser's own keys go on. A tab behind that asks gets a sign and is not brought to the front. An answer counts only after the user has had the box before their eyes for half a second (`Sheet::takesAnswers`);
  a key or a click that comes earlier begins that time anew, and so does a box that comes back to the front. One that has moved takes no click for as long (`takesClicks`), but keys. No key gives an answer that was already down.
  Each tab has room for eight download questions and four other questions, including the one showing.
  Returning to an empty tab used to start an address edit even with a file question showing, so Enter could not answer it.
  `showTab` and `tabAsksToClose` leave the keys with a waiting sheet. A new empty tab starts its edit in `showTab` alone.
  Answering a question starts no edit. An explicit address edit still takes the keys and a later question leaves that edit alone.
  Returning to the front clears the paint time. Only the next paint starts the pause. A change to any
  part of the sheet rectangle also requires a paint and another half second before a click can answer.
  Headings and warnings wrap. Long names keep both ends. Buttons continue on another row where needed.
  `Sheet::layoutFor` retains the layout for the question, width and room. Removing the silence option invalidates it.
  `Ink::linesOf` adds word widths and stops when the sheet has enough lines to decide where to show an ellipsis.
  A full queue tells the user when it refuses a file. Page-initiated form resubmissions count toward silence.
  A login counts unless a user navigation is pending. The challenge has no navigation ID, so a login from
  the old page during that interval can also be shown despite an earlier request for silence.
  From the second question of a page on it can be silenced until the tab shows another page, and those of the page that wait are refused with that. A question about a file outlives the page that sent it
  (`Question::outlivesPage`). In a low window the page's words are cut first and what a field offers next; the browser's own words and the buttons have their place before them (`Sheet::layoutFor`). Every end of the page, the tab or the browser refuses what is open, for a listener that is dropped unanswered stops the engine.
- What a page says before it is left (`beforeunload`) is not shown; the user reads the browser's own sentence. The page's own "no" does not hold it, only the user's "Stay" does
  (`Answer::isGiven`: a question that nobody could see, or that ended with its page, is no "Stay"),
  and it has half a second to ask (`WebPageProxy::askPageBeforeItIsLeft`). Closing the window asks no page.
- Name and password go to the site or proxy that asked and are kept for the session. The question says when they travel unencrypted, and shows the realm in quotes as the
  server's words. Only the schemes that take a name and password are asked for: curl's backend takes any credential as leave to go on with a wrong
  certificate, so that challenge never reaches the user, and there is no way past a wrong certificate.
- **A list never leaves the page's part of the window** (`Menu`). The browser accepts one context menu within two seconds of a right press
  and one page list within five seconds of a key or button sent to that page. It clips control coordinates before adding the page offset.
  A list that cannot show one row closes with no choice. A press outside ends it and reaches the browser controls, but stops over the page.
  A browser menu waits 500 ms after display or movement. A page list waits 300 ms. A press during the pause restarts it. Only a later press
  can choose on release, except when the opening press ends over four points away on either axis after the pause. "Open in a tab behind" sends the
  page the middle click again at that place, so the new tab gets the link's request and not one that seems to be the user's own.
- The finder (`Finder`) asks the page for words and shows two numbers that the page answers. An answer to words that have changed since is passed over. The words are kept when it closes,
  and no other page is asked for them before the user says so.
- **Nothing that a page sends is saved unasked** (`Downloads`). After "Save" the file goes to `~/downloads` under a name that was free (`O_EXCL`), never over another file; the
  name is one line of at most 200 characters, without a place, a leading dot or signs that nobody sees (`fileNameFor`). The network's process writes it into the directory that it shares with the
  browser, and only the browser moves it. Four files per page and 64 in all may wait for a server or the user. At either limit `Downloads::take` calls
  `WKDownloadEnd` immediately and the window gives notice. Both download callbacks follow `DidStart`.
  The engine separately bounds unstarted policy approvals to eight per page process. The taker's
  `comes` callback receives the response's worker flag alongside the length. The network process finishes registering
  the download before its run loop handles cancellation. A user close ends its waiting downloads
  (`tabHasGone`). Curl's default timeout is a minute below one byte per second.
  `Downloads::take` records the source tab and the engine's visit even for a prompt start.
  A file approved before a later commit counts immediately as an earlier file, using the saved
  address. Refuse it when four already wait, without displacing another. A `data:` URL has no
  site even when truncated. Only a current page can be named as its maker.
  `Downloads::pageEnded` groups earlier waits by the departing page's site, or by source tab
  and visit where there is no site. A crash or sleep assigns groups without displacing a wait.
  On navigation or a page's own close, reduce earlier waits to four if possible. Among groups
  with an unanswered server, the largest group gives up its oldest unanswered request. Ties
  go to the group with the oldest wait. Questions already put to the user can occupy all eight
  places in the tab. A request made in front or within 30 seconds of leaving the front spares
  the tab from sleep for 30 seconds from that request. Ordinary network transfers can survive
  sleep. A worker can live in the page process, so a saved worker response keeps the tab awake
  throughout `Stage::Comes`, until the writer finishes or fails.
  A failure before the question gets a line if user-initiated and a notice otherwise. A background
  tab keeps its last file notice. A visit shorter than 500 ms from first display leaves the
  notice with its owner. Check the tab number because a close can reuse its index. When a page closes itself,
  `Window::tabAsksToClose` carries a notice still on screen just like a kept one. Only the front
  tab can take a notice from the screen. `Tab::tellOfFile` alone sets `Until::UserActsEvenAfterClose`.
  A new refusal at page end takes precedence. Without a recipient a closing background tab
  gives its notice to the tab in front. Refusing a file cancels it in both processes
  through `WKDownloadEnd`.
  On a page's own close the opener must have space for the transfer among its earlier files.
  `moveWaiting` changes the tab number before the opener takes the questions. A foreground close
  returns there even for a link opened behind. Without room, an empty replacement tab takes them.
  The answer belongs to `Downloads`. Moving a question preserves the edited name and restarts the pause.
  `Tab::askAboutDownload` counts earlier files separately from the page. A question moves between
  counts once when its page ends. `Window::filesChanged` resets the earlier count at the last
  departure. Before an answer can remove its record, `Downloads::silenceFiles` marks the waiting
  records of that earlier group or the current page and returns their numbers. Already queued
  questions for those files are refused. A mark moves with its file, refuses a later server
  answer with a notice and makes a failure silent. New requests never inherit an earlier mark.
  A file outlives its tab once it is saved and ends with the window, which says so once before it closes.
  `Downloads::move` checks the regular file's size and syncs its writable descriptor. It reserves a free final
  name with `O_EXCL`, verifies the renamed inode and checks close. When a copy is needed, `copyAndClose` writes
  exactly the source length to a hidden sibling, checks sync and close, then the window can publish it. The same
  helper completes chooser copies before giving their names to a page. A failed transfer removes its partial
  output and the window cleans up the private source. If removing a visible target fails too, its line gives
  the actual name and asks the user to check the directory.
  The serial queue holds an exclusive lock through publication where the server provides one.
  Only EWOULDBLOCK or EAGAIN indicates contention. Check the device and inode of our own copy even
  where the server assigns a different owner. Only the sweep requires the user's ID. The queue shares the pending
  name and identity with the destructor. After two seconds it asks a separate thread to remove the copy
  and waits at most half a second longer. The threads share the copy record until both finish. If a
  concurrent cleanup wins the lock just after creation, remove the empty copy if it still has that
  identity and try one more name. A failed initial stat also removes the newly created file.
  On the first copy of a run
  the browser follows the downloads directory like the writer and checks the entries without following
  links. It removes only old `.boosty-<decimal>` files, requiring the same owner, regular file, matching
  inode and a nonblocking exclusive lock. A temporary ENOLCK can leave a writer without a lock.
  Require a modification time more than ten minutes old both before opening and after locking.
  A server may refuse removal. A download cross takes a press only
  after the same file and cross position have been painted there for half a second (`Downloads::wasShown`).
  Any overlap with a question, finder, notice or menu restarts that pause when the cross is uncovered.
- A tab opened only for a file closes and the tab with the link gets the question if it is still there and awake.
  In round 188 (`saves-link`) the network could announce the file before the page ended the load. The question then stayed in the empty tab behind.
  `Window::fileComes` now allows the first request from `loadBehind` in either order. It still counts as `isAsked()` for the address, title, errors and input.
  `wasUsed()` remembers an address submitted in that tab, Reload, Stop, Back, Forward or input to its page even after the request ends. An automatic retry
  of the link leaves it alone. Both the choice of tab and the queued close check for use, a page that has arrived and an address being edited.
  If the user switched to that empty tab, the tab with the question comes to the front when it closes. The queued close carries both tab numbers.
  If the destination has gone, the queued close leaves the empty tab open. An automatic close cannot take the last tab.
  A close in the background leaves focus alone.
- **A page gets a copy of a chosen file, and its name, never where it lies** (`Chooser`). The copies lie in the shared directory with mode 0600 and go with the tab. Regular files only; names that begin with a
  dot are offered only after a dot. The engine tells pages that there are no directories to choose (`DirectoryUploadEnabled` is off).
  A positive size sets the number of bytes to copy, including when a file grows. An early end fails.
  A file served with size zero is read to the end. Downloads still require the exact reported length.
  The copy is known to that process of the page alone: when the page is loaded again in another one, its form comes back without the file (`FileInputType`, `gives-again`).
  A form that is sent takes the file to the website that it goes to, also when that is another one (`sends-other`, `sends-on`, `sends-tab`), and there once more after "Send again", whichever process asks
  (`sends-killed`, `sends-back`). Each copy has a directory of its own named with 128 random bits. Only a
  browser request for that entry can renew permission for the main frame's saved file. A restored child
  frame without permission skips the submission. The parent can finish loading. Boosty tells the user
  about a refused submission in the current tab and clears the callback before releasing the tab.
  A redirect without a body after "Send again" proceeds without another question.
- **A page reads only what its user pastes into it, and what it copies counts only within 5 s after its user's own key or press** ([[sub-webkit]] holds both rules). The window asks the
  clipboard first and sends the key that pastes after it (`Window::paste`); every event in between waits, so the order stays.
  If the page, address edit, finder or field of a question that had the keys at the press has lost them when the text comes, the window drops the paste and says so after the waiting keys (`Window::pasteTarget`;
  runs `clip-moves`, `clip-closes`, `clip-asks`). Each waiting event records who has the keys and what lies under the pointer.
  `Window::deliver` drops stale input. A user action earlier in the queue can redirect the following keys, as when changing tabs.
  Releases still retire holds. `TileScreen` timestamps the batch on the reader thread, before dispatch. Paper steps take their own time.
  Before checking a queued target the window retires stale menus and drags. A line edit keeps its
  selection if the filtered insertion is empty or would exceed its limit. `LineEdit::fits` counts the
  remaining text and the filtered paste in UTF-16 units so the latter case gives a notice.
  The recorded time decides the pauses on boxes and lists. Leaving the address edit restarts the box pause except for a click in that box.
  What is copied is plain text of at most 1 MiB without control characters but TAB and LF (`Clipboard::clean`): a page could
  hide a command for a terminal among them. A field with a password copies nothing, and a copy that has nothing left after that is refused, so that no page empties the clipboard. On a tile the clipboard is the browser's own (`OwnClipboard`) until the desktop gives a program with a tile the address of its clipboard.
- **What a user drags stays in its page's process** (`Window::m_drag`, [[sub-webkit]]). The browser hears that a drag wants to begin and gets a picture for the pointer, which it reads only when that has four bytes for each point
  and lies whole in what the page's process has shared (`PageDrag::begins`); it lets it begin only while the button is
  down that this page got. From then on the page gets no event of the mouse but where the pointer is over it. Outside of the page the drag is nowhere, and a button that goes up there drops nothing. Escape, any other key but Control and its like, another tab,
  another page and the loss of the input end it, and the window looks for that before each picture as well (`lookAfterDrag`). The press after a drag is a first one, wherever it is. The sign beside the pointer is the browser's.
- `Screen` hands out one picture at a time. It may be painted until `show()` gives it back with the rectangles that changed; each lies inside the picture.

## Mechanism

`Window` owns the tabs and one `Screen`. All that changes is united in a `Region` and painted once per turn of the loop (`schedulePaint`), at most 16
rectangles, more become their bounds. The two lines are drawn by `Ink`: boxes and signs with Skia, text with WebCore's own `FontCascade`, so that they have
the fonts that pages have. The page's part is `WKPagePaint` straight into the picture, 62 lines below its top. Above the page lie, from the back to the front, the lines of
the files that are saved (at the bottom, four at most), the question, the finder, the notice and the list.

`Sheet` and `Menu` hold the answer and give it out in their destructor, after the tab or the window has let go of them: what comes of an answer may open the next question, or close the tab.
A sleeping tab is one whose process was ended (`WKPageTerminate`), nothing else. WebKit writes the words of the forms and the place in the page into the history when a page stops being visible, and
`WKPageReload` without a process goes to that entry in a new one. `WKContextSetMemoryIsShortCallback` calls when the user's memory account changes its level; on Linux nobody counts, and the test's step `short` says it.

`Chooser` lists what begins like the last part of the line, at most 8 names, and copies what was chosen. `Downloads` renames the complete file, or copies it when `~/downloads` lies on another file system.
A copy (Ctrl+C) that a page has not made yet when its user pastes is waited for (`WKPageCallWhenHandled`, two seconds at most, and that once). When the text that is pasted is still what a page of this browser copied last,
by the number that the clipboard gave that copy, the page gets the markup too.

`Tab` is one `WKView` with its clients. An eligible middle-click or Ctrl-click opens a link behind the current tab,
after earlier links opened from it (`linkedFrom`, `WKNavigationActionIsForPageOfItsOwn`, `Window::openBehind`).
The frame must be allowed to open pages without passing on its sandbox.
Before answering the policy listener, the tab asks `WKNavigationActionCopyRequestForNewTab` for a copy. Only a GET without a body for HTTP, HTTPS or a file
can open behind. A different or missing site on either side marks the copy cross-site. A link already marked cross-site stays so.
The request in `Tab::Wanted` carries the link's source through retries and `takeRequestFrom`, including for a file.
The pending address stays on the line. WebKit distinguishes the link from an address entered by the user.
A failed copy or the 80-tab limit can give the current tab a notice. A background link without an opening
press returns silently. `window.open` and `target=_blank` can come to the front only when the opener is current,
takes input and the user is outside the address field.

When a process ends the engine restores the current history item to the entry for the last page shown (`WebBackForwardList::standAtPage`).
Ctrl+R retries a pending or failed request first. Otherwise a reload needs a page with a way back. The tab keeps the navigation
that its own request began (`WKPageBeginLoad`, `WKPageBeginReload`, `WKPageBeginGoingTo`), and only the end of that one is the end of what the user asked for. Another place
in the page that is there (`#part`, an address that the page gave itself) is no load: the page's process says that the navigation got no loader (`WebPage::lookForLoaderOf`, `DidEndNavigationInPage`), and the tab hears `didSameDocumentNavigation` with that navigation.
No address decides that, for the page may change its own on the way. A step through the history is one of those that get no loader, and it has two traps. The page's process first asks the browser whether it
may go, and until the answer is there no loader has the number: `WebPage::keepNavigationFor` keeps it for the answer, so that no other load takes it and nobody calls it lost. And any load of the page in that time makes
the engine forget that it was to go anywhere, without a word. So the browser notes what the page did (`WebPageProxy::m_isPageThere`): that it went to the very item that was asked for (`pageGoesTo`, told by
`BackForwardGoToItem`) and that this one is an entry of the document that is there, or that its own address became the one that was asked for, whatever stands behind the `#`. Without that note the step was lost, and it is begun again like every other
request. Where the list stands afterwards decides nothing: a page may push an entry as soon as it hears that its user went back (`back-pushes`). A load that a link had begun in another process is put aside when the page has gone where its user wanted
(`putOtherLoadAside`, run `back-slow`).
`Tab::goTo` keeps both the item and a request for its address. A page may have supplied that address, so the request
has an unknown source (`WKURLRequestCreateForHistoryFallback`). `Tab::ask` tries the item first. If the step fails to
start, it releases the item and uses the request (`forward-gone`, `forward-lost`). A replacement tab has no such entry
and takes the request directly. The same source survives every retry, including for a file.
On Ctrl+R, `Tab::reload` first retries any pending request. Otherwise `WKPageBeginReload` reloads the committed visit.
The engine keeps the visit's Fetch Metadata site and SameSite decision through a process restart and on each history step.
`WKPageCopyRequestForReload` saves a request for `takeRequestFrom` in case a replacement tab has to finish the reload.
Only a direct visit with unrestricted site disposition can use the address alone. A missing visit gets the unknown source.
A second step counts from the first while its page is pending (`Tab::itemToGoTo`, `WebBackForwardList::itemOneStepFrom`, `back-twice`).
A return to the current item cancels a pending step to another document only while the page is still at that item
(`WKPageIsStillAt`, `back-forth`). Steps within a document go to the engine (`back-forth-in`). The engine's part of the series sees to it
that every such load has an end: `WebPageProxy::lookAfterAwaitedNavigation` asks after every way in which a load can go (another page came, the provisional page
went, a process ended, the table of navigations was cleared) whether the awaited one is still under way, and tells the tab when it is not. A page's process that answers questions and never asks for leave to
load what it was given has dropped it: the second answer without that question counts as a loss (`askForAnswer`, `hasAnswered`; the question goes to the network's process first, as the load does, and so comes to the page after it). One such question is open at a
time (`m_askedFor`): a page that was busy answers all that waits before it reads what the browser says to its own question (`back-busy-long`). What the page's process says of a load counts only for what the browser has let it do. Before it was given leave, any failure
of the awaited load is an end that the page has put to it (`isBelieved` in `didFailProvisionalLoadForFrameShared`); an address and a step back are the answer of a form only when the entry in the history has the form's words; and a question about another website under that load's number
is one of the page's own. (That a page is loaded once more by sending its form again the page's word decides: after `replaceState` the entry has no such words, and the form would go out without a question.) Whether something loads at all is the
engine's word too (`WKPageIsLoading`).

`TileScreen` is the picture in a tile, through the C client that SDL has as well (`thyla_tap.c`). `PaperScreen` stands in for it on a Linux machine: it reads
steps (keys, clicks, a size; a step of the mouse waits until the page's own picture is there) and copies to its paper only the rectangles that it was told of, so a change that was not told of is seen. Its steps `line`,
`notice`, `trouble` and `because` read what the window painted last (`ScreenClient::State`). `TileTest.cpp` plays the display itself, so that `TileScreen.cpp` runs on
Linux too: a display that refuses, dies, hangs or closes the window.

The paper step `count` asks the front tab once for the estimates in [[sub-webkit]]. It prints `paper: count` and the tab number, `kept` (1 if the window
holds a navigation, request or history item for retry), `entries`, live `frames`, `savedFrames` during handoff, `mapped` and distinct `navigations`, and substring `slices`.
Each byte pair is written as `used/reserved`. Add `list` (the list and its vector), `history` (the entries together) and `loads` (what the loads add).
Compare `history` with `separate` (sum of entries measured individually). The other figures are `current`, `largest` and `saved` (what the earlier trees add to the live ones).
With no front tab or on arithmetic overflow it prints `paper: count incomplete`. Ordinary screen state queries do no counting.

On the device `ls-halcyon-boosty` types into a Halcyon session and reads the tile's title, which is the page's own and which the status bar says on the serial
line. Its pages are those of the Linux tests, served by `curl-peer.py`. It takes the page's place in the tile from two answers of the page to the pointer, cuts
that part out of a picture of the screen (`tile-look.py`) and asks that every point is the one that `pagepaint` gives for a page of that size. That a
certificate is refused is read from the peer: the browser's alert came and no request did. It visits no public site, for a window says the
port's own name to every server; the public roots are tried by `ls-webkit`, under another name.

## Data structures

- `Window::m_tabs`, `m_current`: at most `mostTabs` (100). At `mostTabsForPages` (80) tabs in total only the user can add more.
- `Tab::m_sheet`, `m_questions`: the question that the user sees and those behind it. `Tab::m_isPageSilenced` holds until another page is there.
- `Tab::m_isAsleep`, `m_nameAsleep`, `m_lastSeen`, `m_writtenPage`: a tab without a process, what its tab goes on saying, and what decides who sleeps first.
- `Window::m_menu`, `m_finder`: one each, of the page in front; they go with that page.
- `Window::m_waiting`, `m_pasteThen`: the events that came while the clipboard was asked.
- `Downloads::File`: asked, comes, moves, here or lost. The engine's download object goes when the file is complete or has failed.
- `Tab::m_wanted`, `m_navigation`: what the user asked for (an address with what goes along, the page once more, or an item of the history), and the navigation that is to bring it. With a request and
  without a navigation it has failed, and a trouble says why. `m_timesLost` counts how often it was ended by somebody else.
- `Tab::m_end`: why the page's process has ended.
- `Tab::m_maker`, `m_opener`: who wrote a page without an address, by the engine's word, and the tab that opened this one.
- `Window::m_held`: each key that is down, whose it is (tab and page; 0: the browser's own) and its character.
- `LineEdit`: a text, a caret and the other end of the selection, moved by whole characters as people see them.
- `Tile::m_offer`, `m_isTakingOffer`: the size that the compositor wants last, and whether one is being taken. While either is there, an offer of the
  picture's old size is an offer too, not a wish to have the picture again.

## Concurrency

Everything but the surface is the main thread's. The tile's queue makes all calls that wait for the compositor (`present`, `reweave`, `title`, `close`),
one after the other; the reader's thread only reads events and hands them to the main thread. The pixels are written by whoever has the picture: the main
thread between `pictureIsHere` and `show`, the queue otherwise. The reader ends before the surface is closed, for it reads through it. At the program's end
the main thread waits two seconds at most for each of the two (`Tile::close`), so that a display which does not answer keeps no engine from its end.
Work that a slow file server could hold up has queues of its own: looking up names and copying a chosen file (`Chooser`, a queue each), moving a complete file (`Downloads`). Each leaves when it is told that it is over
(`m_isOver`, `Shared::isOver`), and its answer goes to an object that may be gone (`WeakPtr`, or the box `Window::m_self`). The end of the program waits two seconds at most for the queue that moves files.
The window's end first lets go of the list, the finder and the tabs: what they still owe an answer for reaches the rest of the window.
What crosses between them is a value or a copy: a WTF `CString` counts its users for one thread only, so the title goes to the queue as an `isolatedCopy()`.

## Invariants enforced

The engine's launcher and the kernel decide what a page can reach ([[sub-webkit]]). The window clips a page's pixels
to the rectangle below the address line and limits page titles to one line. The crossing of the upper border identifies
a browser notice. Position inside the page rectangle alone cannot identify the author of a message.

## Error paths

- No display: a line on the terminal, status 1. The compositor ends: the window waits `THYLA_TAP_RETURN_MS` for another one and keeps its pages meanwhile;
  without one it ends.
- A size for which there are no pixels, or a picture that is refused: that surface shows nothing any more and nobody else says so. A quarter of a second later,
  if the display has not closed the window by then, the window begins anew on another surface; after three failures within ten seconds of each other it ends
  (`Tile::surfaceFailed`).
- The display dies: whatever was held down goes up (`Event::Kind::AllUp`).
- Pages linked by a live opener can share a process and end together. An ended page normally keeps its last address and shows
  `This page has ended`. During an awaited request the tab can retry or show `This page did not load` (`Tab::processEnded`).
  A process swap (`kWKProcessTerminationReasonRequestedByClient`) is no trouble.
- A provisional failure of the user's navigation can replace the page with `Tab::Trouble`. A failure of another navigation
  can leave the page in place and give the current tab a notice (`Tab::failed`).
- A crash reads as a shortage during critical pressure within one thirty-second of the page account's
  own limit or for one second after leaving it (`kWKProcessTerminationReasonExceededMemoryLimit`).
  The monitor ends with the process. A final query also covers launches without a monitor slot.
  A change between observations can go unreported. See [[sub-webkit]].
- A sleeping page that does not come back has a trouble like any other load that failed.
- A file that breaks off, finds no room, or meets 1000 files of its name: its line says "Not saved" and why. A download that needs a name and password is refused.
- The clipboard does not answer within two seconds, refuses, or the text is too large: a notice; what was copied before is still there, and the keys that waited go on without the text.

## Performance

Not measured on Thylacine. A turn paints what changed and nothing else; the picture is presented by the queue, so a slow compositor holds up no page.

## Prosecution

- A page that wants to be taken for another: does any text of its own reach the address line (it must not), or stay long enough in the site's part to push the
  registered name out of sight? Does the sign stand while its page is not there? Does it get a key while the line names another one?
- What ends a load that the user asked for? Each way needs an answer in `lookAfterAwaitedNavigation`: a load that goes without a word leaves the line, the
  keys and the page apart for good. The engine has one place for a load that needs another process, so a page that goes on takes it from the user, to another site (`roams-late`, `roams-back`) or within its own (`homes`). The load that is put aside there says "cancelled" (`ProvisionalPageProxy::cancel` sets `WebPageProxy::m_isProvisionalPagePutAside`, whoever calls it) and is begun again; without that it counts as one that its own website ended, and the user reads so of a site that has done nothing.
  Only an error with the code of "cancelled" is an end of that kind: a file that the window refuses has the same type (`refuses-far`).
- The answer of a form is looked for in the cache first. That load fails when it is not there, and the next one, which asks whether the form may be sent again, takes its number along (`FrameLoader::retryAfterFailedCacheOnlyMainResourceLoad`; `back-form`, `back-form-far`). "Not now" ends what the user has asked for only when the question came of that; a page that goes back by itself leaves it alone (`asks-own`).
- What the page's process still has before it when its user ends a load: the browser's leave to go back may come after the end (`WebPage::stopLoading` forgets the question; `back-escape`).
- A tab that a page has opened without an address has no entry in the history. When its process is gone nothing can be loaded again, no process is begun for it, and nothing says that Ctrl+R would help (`WKPageBeginReload`, `Tab::withWayBack`; `ended-nothing`).
- With five transfers paused at one server, can a service worker answer a worker
  waiting at that server? Exercise both a new request (`loads-sync-served`) and
  an earlier request shared by two events (`loads-sync-served-late`), and one of low
  priority that needs its server's leave first (`loads-sync-served-asks`). Fault 446
  drops the caller and the service worker check together on a CORS preflight.
- Every new state of a tab: what does the line say, who has the keys, what ends it? `windowtest.sh` has a run for each.
  `windowplant.py` takes each of these rules back once, and `windowplanted.sh` asks that its run turns red then. The step `losses!` reads how often the user's request was ended by others (`Tab::timesLost`): a run that
  arrives in the end says nothing of the way there.
- An answer that nobody gave: can a question, a list or a file be decided by a key that was down before, by a click meant for what lay there before, or by the page? Is every listener answered on every way out?
- A tab that sleeps: is there anything in it that the engine cannot bring back? Whatever is added to a page's state needs its line in `Tab::maySleep`.
- Where does a file's name or path come from, and who reads it? The sender's name goes through `fileNameFor`; the user's own path is never told to a page, also not in an error.
- What can a page's process say that no page can say? `forged.html` sends such messages from inside (a picture that is shorter than it says, another site's name for a box, the browser's list without a click, the clipboard once more), in
  runs `forged-*` that only the planted build has.
- What does a page learn from the clipboard without a paste, and what can it put there without its user?
- Every rectangle that reaches `show` must lie in the picture (`PaperScreen` asserts it) and every changed point in one of them (the step `whole`).
- A picture that is used after it was given back or after the surface went: `m_isPictureOut`, `takePicture`.
- A tab that closes from inside one of its page's own calls (`tabAsksToClose` waits for the next turn).

## Seams

- No menu of the browser's own beside the address line. Nothing is dragged from one page or program to another. Order and shape: `docs/BROWSER-CHROME-DESIGN.md`.
- The desktop's clipboard: `Screen::clipboard()` is the place for it. A program with a tile gets no address of that service yet.
- The tile's client has no call for the pointer's shape.

## Caveats

- Of a page that slept, what only its scripts held is lost, as after loading it again.
- How much memory is short is the kernel's word at the browser's account. A page's own account may be at its limit while the user's is not; that ends or relieves the page alone.
- A page that was silenced cannot offer a file either; a notice says so.
- A page that takes the answer of a form as its own way to reload is never put to sleep, and a tab that its user wrote one letter into neither. Thirty of those, and no other tab opens.
- Files whose server never answers keep their places until their tab goes.

## Provenance

Written 2026-12-26 for B-6b; votes 239 (a line of tabs), 237 (the CPU paints) and 242 (a search engine that the user names). The
second review of the window (2026-12-26) is where the rules on who made a page and on leaving one come from; the third (2026-12-27) made back, forward and
loading again requests like an address.
The first review of the half with tabs, questions and files (2026-12-28) is where the rules on names of frames, on the box's pause, on room for the browser's own words, on tabs that never sleep and on workers' processes come from.
