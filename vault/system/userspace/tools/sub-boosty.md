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
  - usr/boosty/Screen.h
  - usr/boosty/TileScreen.cpp
  - usr/boosty/PaperScreen.cpp
  - usr/boosty/TileTest.cpp
  - usr/ports/webkit/tests/linux/window.html
  - usr/ports/webkit/tests/linux/second.html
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
updated: 2026-12-31
---

## Purpose

`boosty` is the browser that a user sees: a line of tabs, an address line and the page of the open tab, in one tile of Halcyon. The engine is WebKit
([[sub-webkit]]); this program is its client through the C interface and holds everything that is not a page. It is compiled inside WebKit's own build
(`Tools/Boosty/CMakeLists.txt` of the series takes the directory as `BOOSTY_DIR`), because all engine libraries are static and one program plays all roles:
as `WebKitWebProcess` or `WebKitNetworkProcess` in `argv[0]` it is a page's or the network's process and never opens a window, and under the name
`pagepaint` it is the program that paints a page without one, which the engine's tests use: they try the program that a user has.

## Contract

- `boosty [--private] [--] [ADDRESS...]` (`/webkit/bin/boosty`, a link to `/webkit/boosty`) opens one tab per address up to the 24-tab limit. Without an address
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
  Outside the field the window takes Escape only when `Tab::canStop` holds. Otherwise the page can receive it.
- Who was told that a key or a button went down is told of its repeats and that it goes up, and nobody else (`Window::m_held`, `m_pressedTab`). The display
  names a key's character only for the press, so the window keeps it for the release. A page that loses the input is told that all goes up (`settleInput`); a
  button goes up outside of the page, so that it is no click. "Who" is a tab and the page in it (`Tab::pagesSoFar`): the next page of the same tab hears
  nothing of what the one before it saw go down.
- `Tab::takesInput` requires a page and excludes a pending user address, a history step and a displayed error. A reload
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
- `tabAsksToClose` preserves an edit or a pending user destination in the replacement tab. A tab opened by a page
  leaves the address field alone. Closing it while it is current selects its opener if still present (`neighbourOf`).
- Each key or button press delivered to a page allows one opening (`takeLeaveToOpen`). At 20 tabs in total,
  including the user's tabs, `mostTabsForPages` stops both page openings and background links. The user can open
  the remaining four tabs directly.
- A user who only looks at the address in the field sees it from its beginning, without a name or a password, and a mark where it is cut (`m_isUntouched`).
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
- `Screen` hands out one picture at a time. It may be painted until `show()` gives it back with the rectangles that changed; each lies inside the picture.

## Mechanism

`Window` owns the tabs and one `Screen`. All that changes is united in a `Region` and painted once per turn of the loop (`schedulePaint`), at most 16
rectangles, more become their bounds. The two lines are drawn by `Ink`: boxes and signs with Skia, text with WebCore's own `FontCascade`, so that they have
the fonts that pages have. The page's part is `WKPagePaint` straight into the picture, 62 lines below its top.

`Tab` is one `WKView` with its clients. An eligible middle-click or Ctrl-click opens a link behind the current tab,
after earlier links opened from it (`linkedFrom`, `WKNavigationActionIsForPageOfItsOwn`, `Window::openBehind`).
The frame must be allowed to open pages without passing on its sandbox.
Before answering the policy listener, the tab asks `WKNavigationActionCopyRequestForNewTab` for a copy. Only a GET without a body for HTTP, HTTPS or a file
can open behind. A different or missing site on either side marks the copy cross-site. A link already marked cross-site stays so.
The request in `Tab::Wanted` carries the link's source through retries and `takeRequestFrom`, including for a file.
The pending address stays on the line. WebKit distinguishes the link from an address entered by the user.
A failed copy or the 20-tab limit can give the current tab a notice. A background link without an opening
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

On the device `ls-halcyon-boosty` types into a Halcyon session and reads the tile's title, which is the page's own and which the status bar says on the serial
line. Its pages are those of the Linux tests, served by `curl-peer.py`. It takes the page's place in the tile from two answers of the page to the pointer, cuts
that part out of a picture of the screen (`tile-look.py`) and asks that every point is the one that `pagepaint` gives for a page of that size. That a
certificate is refused is read from the peer: the browser's alert came and no request did. It visits no public site, for a window says the
port's own name to every server; the public roots are tried by `ls-webkit`, under another name.

## Data structures

- `Window::m_tabs`, `m_current`: at most `mostTabs` (24); the 25th is refused with a sentence.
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

## Performance

Not measured on Thylacine. A turn paints what changed and nothing else; the picture is presented by the queue, so a slow compositor holds up no page.

## Prosecution

- A page that wants to be taken for another: does any text of its own reach the address line (it must not), or stay long enough in the site's part to push the
  registered name out of sight? Does the sign stand while its page is not there? Does it get a key while the line names another one?
- What ends a load that the user asked for? Each way needs an answer in `lookAfterAwaitedNavigation`: a load that goes without a word leaves the line, the
  keys and the page apart for good. The engine has one place for a load that needs another process, so a page that goes on takes it from the user, to another site (`roams-late`, `roams-back`) or within its own (`homes`). The load that is put aside there says "cancelled" (`ProvisionalPageProxy::cancel` sets `WebPageProxy::m_isProvisionalPagePutAside`, whoever calls it) and is begun again; without that it counts as one that its own website ended, and the user reads so of a site that has done nothing.
  Only an error with the code of "cancelled" is an end of that kind: a file that the window refuses has the same type (`refuses-far`).
- The answer of a form is looked for in the cache first. That load fails when it is not there, and the next one, which asks whether the form may be sent again, takes its number along (`FrameLoader::retryAfterFailedCacheOnlyMainResourceLoad`; `back-form`, `back-form-far`).
- What the page's process still has before it when its user ends a load: the browser's leave to go back may come after the end (`WebPage::stopLoading` forgets the question; `back-escape`).
- A tab that a page has opened without an address has no entry in the history. When its process is gone nothing can be loaded again, no process is begun for it, and nothing says that Ctrl+R would help (`WKPageBeginReload`, `Tab::withWayBack`; `ended-nothing`).
- Every new state of a tab: what does the line say, who has the keys, what ends it? `windowtest.sh` has a run for each.
  `windowplant.py` takes each of these rules back once, and `windowplanted.sh` asks that its run turns red then. The step `losses!` reads how often the user's request was ended by others (`Tab::timesLost`): a run that
  arrives in the end says nothing of the way there.
- Every rectangle that reaches `show` must lie in the picture (`PaperScreen` asserts it) and every changed point in one of them (the step `whole`).
- A picture that is used after it was given back or after the surface went: `m_isPictureOut`, `takePicture`.
- A tab that closes from inside one of its page's own calls (`tabAsksToClose` waits for the next turn).

## Seams

- No menu, dialogs, search in a page, `<select>` lists, context menu, clipboard, drag and drop, downloads or sleeping tabs yet; a form is not sent a second time. Order and
  shape: `docs/BROWSER-CHROME-DESIGN.md`.
- The tile's client has no call for the pointer's shape.

## Caveats

- The undo list of a page is as long as its process likes; its bound belongs to the memory that a tab may take (B-6d).

## Provenance

Written 2026-12-26 for B-6b; votes 239 (a line of tabs), 237 (the CPU paints) and 242 (a search engine that the user names). The
second review of the window (2026-12-26) is where the rules on who made a page and on leaving one come from; the third (2026-12-27) made back, forward and
loading again requests like an address.
