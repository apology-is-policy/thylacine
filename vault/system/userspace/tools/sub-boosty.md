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
audit: hard
guarded-by: []
validated-by: [prose]
locks: []
hazards: []
abis: []
design: [docs/BROWSER-CHROME-DESIGN.md]
created: 2026-12-26
updated: 2026-12-28
---

## Purpose

`boosty` is the browser that a user sees: a line of tabs, an address line and the page of the open tab, in one tile of Halcyon. The engine is WebKit
([[sub-webkit]]); this program is its client through the C interface and holds everything that is not a page. It is compiled inside WebKit's own build
(`Tools/Boosty/CMakeLists.txt` of the series takes the directory as `BOOSTY_DIR`), because all engine libraries are static and one program plays all roles:
as `WebKitWebProcess` or `WebKitNetworkProcess` in `argv[0]` it is a page's or the network's process and never opens a window, and under the name
`pagepaint` it is the program that paints a page without one, which the engine's tests use: they try the program that a user has.

## Contract

- `boosty [--private] [ADDRESS...]`: each address in a tab of its own; without one an empty tab with the address line in focus. `--private` keeps nothing
  that websites leave. It ends with 0 when its window is closed or the user closes its last tab, 1 when there is no display, 2 for a wrong option. A page
  that closes itself ends no browser: the last tab stays as an empty one.
- What is typed goes nowhere until it is an address (`destinationFor`): https by default, http for this machine and for a number of the own
  network (`isLocal`), `/` and `~` for files.
  One word is an address when it holds a dot or a colon, is `localhost`, or a slash follows its first part; `what?`, `c#`, `3.14` and
  `error: no such file` are words.
  Words that are no address go to the search engine that the user has named, and to nobody while none is named: a line `search ADDRESS` in `~/lib/boosty`,
  a https address (http for this machine) with one `%s` behind the name of its site (`searchFor`). The words are escaped but for letters, digits and `-._~`. Without one they get a sentence. No name is looked up to
  find out what was meant.
- The browser's own keys are taken before a page sees them (`Window::handleShortcut`), so no page can keep its user, and they do their work once however long
  they are held.
- Who was told that a key or a button went down is told of its repeats and that it goes up, and nobody else (`Window::m_held`, `m_pressedTab`). The display
  names a key's character only for the press, so the window keeps it for the release. A page that loses the input is told that all goes up (`settleInput`); a
  button goes up outside of the page, so that it is no click. "Who" is a tab and the page in it (`Tab::pagesSoFar`): the next page of the same tab hears
  nothing of what the one before it saw go down.
- **Keys and buttons go to a page only while the address line names that page** (`Tab::takesInput`): not while another one that the user asked for is on its
  way, nor under a trouble. Escape or Alt+Left gives the page back that is there. The wheel still moves a page that is seen. A click goes only to a page whose own
  picture is on the screen (`Tab::takesClicks`), a key also before that.
- **No page can keep its user from leaving it.** An address, a step back or forward and Ctrl+R are one kind of request (`Tab::Wanted`). It ends only by coming, by failing with a reason of its own, or by the user. If the page that is there
  puts an end to it (it goes somewhere itself, it stops all loads, its process ends), the request is begun again (`Tab::wasLost`, `Tab::beginAgain`); from the fourth time on the page's process
  is ended first, and after the sixth a trouble says so. A page that does not answer is not asked whether it may be left: its process is ended
  (`WKPageStandsInTheWay`, `WKPageDoesNotAnswer`). While something is awaited the page is asked every second whether it still answers (`m_askTimer`, `WKPageAskForAnswer`), for it may begin to hang after it was asked.
  A process that has shown nothing yet is no page that is silent: it may take as long to begin as it needs (`WebPageProxy::needsAnswer`).
  A page that does not answer while nobody wants to leave is left alone, and a notice says that Ctrl+R ends it.
- A page that is loaded once more is still the page that is there (`Tab::isReloading`): it keeps the address line, the keys and the clicks, and when the user goes on in it, or it goes on by itself, the reload is given up and not begun again.
- What ended a load is said by the engine, not guessed: "cancelled" is the word of the page that is there, and a site that ends its own load has another one
  (`kWKErrorCodeThylacineEndedItself`), which is a trouble and costs the page that is there nothing. Of a site that ends its load in the process of its own page that is there nobody can tell the two apart: it loses that page's process at the fourth time.
- The address is the committed page's, or what the user asked for themselves (`Tab::isAsked`); that one has no sign (a lock, or an open one) and nothing of
  it is in full ink. A page without an address of its own is `about:blank` and says which site made it. The
  engine says who that is (`WKPageCopyOriginOfPage`), never the order in which pages came: a page may lead a tab of another site's to `about:blank` and write
  in it. After the commit the picture of the page before stays
  300 ms at most, then the ground is shown until the new page has painted (`m_awaitsPicture`, `m_isCovered`). When the display wants that place painted
  in the meantime, it gets the ground (`pictureWasDamaged`).
- No page touches the address line while the user writes in it: a tab that closes itself or that a page opens leaves the text, the caret and the keys where
  they are (`tabAsksToClose`, `openTabFor`), and what the user has asked for in a tab outlives the page that closes it. A page opens one other page for each
  press that it was given (`takeLeaveToOpen`), and pages leave the last four places to the user, also with links that open behind (`mostTabsForPages`). A tab
  that a page opened leads back to the one that opened it when it is closed (`neighbourOf`).
- A user who only looks at the address in the field sees it from its beginning, without a name or a password, and a mark where it is cut (`m_isUntouched`).
- What the browser says hangs from the address line and breaks the line above the page (`noticeRect`), which no page can draw. Why a page did not come is
  said in the browser's words, chosen by the error's number (`wordsOf`). A notice about something that passes by itself (a page that is awaited, one that
  does not answer) goes when it has passed (`TabClient::Until`).
- The registered part of a host is in full ink, whatever else has to be cut (`shownAddress`, `Window::paintAddress`); a name before an `@` is not shown;
  a name with letters that can be taken for others is shown in Punycode by the engine's rule (`WTF::URLHelpers::userVisibleURL`), which lets other mixtures of
  scripts pass. Longer than 4096 characters nothing is shown, and a name that would be cut by that is not shown at all.
- A page's title is one line without control characters, line separators and signs that turn the writing direction (`oneLine`), and 1000 characters at most;
  in an address and a file's name a stand-in shows where such a sign was. What a tab shows is made once for each change (`Tab::describe`).
- Colours come from `HALCYON_PALETTE` (`role=RRGGBB` lines), which Halcyon gives every program that it hosts.
- **Tabs behind give way.** Each page takes a process, and WebKit ends the browser when it cannot make one more thing that it needs. Above 24 processes of
  pages (`mostProcesses`), or while less than an eighth is left of what the user's programs or the machine may use (`WKContextIsMemoryShort`), first the pages go that the
  engine keeps for the way back, then the tab that was not seen for the longest time falls asleep: its process ends, its name and address stay, and it is loaded again when
  it is shown, with the words in its forms and the place in the page (`Window::makeRoom`, `Tab::fallAsleep`, `Tab::wake`). While memory stays short one more goes each second.
  Never one that is in front, plays sound, has a question open, that its user has written or dropped something into, that holds a file its user chose, that was the answer to a form,
  shares its process with another tab, or has no address of `http`, `https` or `file` (`Tab::maySleep`, `Window::nextToSleep`): nobody could bring back all of it.
  A page that is being loaded is spared for 30 s after it came or was last seen, so one whose server never comes to an end has no better place than others. When nobody can sleep it is asked again every 5 s,
  6 more processes are allowed (`spareProcesses`), and then no other tab.
  Workers that cannot run beside a page of their site have processes that no tab stands for: the engine makes four at most, each with a quarter of a page's memory
  (`WebProcessPool::hasPlaceForWorkers`), and `WKContextCountPageProcesses` leaves them out.
- **A page's question hangs from the address line and belongs to its tab** (`Sheet`): `alert`, `confirm`, `prompt`, leaving a page that asks for it, sending a form again, name and password, a
  file that comes and a file that a page wants. The heading is the browser's and names the page by what the browser itself knows of it,
  a frame with both names: "ads.example, in a page of bank.com, says" (`Tab::nameOf`). While it stands that page gets no
  key and no click, and the browser's own keys go on. A tab behind that asks gets a sign and is not brought to the front. An answer counts only after the user has had the box before their eyes for half a second (`Sheet::takesAnswers`);
  a key or a click that comes earlier begins that time anew, and so does a box that comes back to the front. One that has moved takes no click for as long (`takesClicks`), but keys. No key gives an answer that was already down. Three more may wait behind it, what comes beyond is refused.
  From the second question of a page on it can be silenced until the tab shows another page, and those of the page that wait are refused with that. A question about a file outlives the page that sent it
  (`Question::outlivesPage`). In a low window the page's words are cut first and what a field offers next; the browser's own words and the buttons have their place before them (`Sheet::layoutFor`). Every end of the page, the tab or the browser refuses what is open, for a listener that is dropped unanswered stops the engine.
- What a page says before it is left (`beforeunload`) is not shown; the user reads the browser's own sentence. The page's own "no" does not hold it, only the user's "Stay" does
  (`Answer::isGiven`: a question that nobody could see, or that ended with its page, is no "Stay"),
  and it has half a second to ask (`WebPageProxy::askPageBeforeItIsLeft`). Closing the window asks no page.
- Name and password go to the site or proxy that asked and are kept for the session. The question says when they travel unencrypted, and shows the realm in quotes as the
  server's words. Only the schemes that take a name and password are asked for: curl's backend takes any credential as leave to go on with a wrong
  certificate, so that challenge never reaches the user, and there is no way past a wrong certificate.
- **A list never leaves the page's part of the window** (`Menu`), for the words in a `<select>` are the page's. The browser's own menu (right button, Menu key) opens only
  in answer to a press that the window has sent to that page, one for each, and an item counts 300 ms after it was shown: no page puts "Paste" under a hand that clicks something else. A page's list has its place below the notice and the finder and above the lines
  of files (`Window::menuRoom`), and goes when a notice comes; one that moves waits 300 ms anew. "Open in a tab behind" sends the
  page the middle click again at that place, so the new tab gets the link's request and not one that seems to be the user's own.
- The finder (`Finder`) asks the page for words and shows two numbers that the page answers. An answer to words that have changed since is passed over. The words are kept when it closes,
  and no other page is asked for them before the user says so.
- **Nothing that a page sends is saved unasked** (`Downloads`). After "Save" the file goes to `~/downloads` under a name that was free (`O_EXCL`), never over another file; the
  name is one line of at most 200 characters, without a place, a leading dot or signs that nobody sees (`fileNameFor`). The network's process writes it into the directory that it shares with the
  browser, and only the browser moves it. Four of one tab may wait, for their server or for their user, and 64 in all; one more is refused with a notice, and those of a tab
  go with it (`Downloads::take`, `tabHasGone`). There is no limit of time for a server. A tab that was opened for a file alone goes when the file comes, unless its user writes an address into it or has done something there. A file outlives its tab once
  it is saved and ends with the window, which says so once before it closes.
- **A page gets a copy of a chosen file, and its name, never where it lies** (`Chooser`). The copies lie in the shared directory with mode 0600 and go with the tab. Regular files only; names that begin with a
  dot are offered only after a dot. The engine tells pages that there are no directories to choose (`DirectoryUploadEnabled` is off).
  The copy is known to that process of the page alone: when the page is loaded again in another one, its form comes back without the file (`FileInputType`, `gives-again`).
  A form that is sent takes the file to the website that it goes to, also when that is another one (`sends-other`, `sends-on`, `sends-tab`), and there once more after "Send again", whichever process asks
  (`sends-killed`, `sends-back`).
- **A page reads only what its user pastes into it, and what it copies counts only within 5 s after its user's own key or press** ([[sub-webkit]] holds both rules). The window asks the
  clipboard first and sends the key that pastes after it (`Window::paste`); every event in between waits, so the order stays. What is copied is plain text of at most 1 MiB without control characters but TAB and LF (`Clipboard::clean`): a page could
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

`Tab` is one `WKView` with its clients. A link that is clicked with the middle button or with Control opens behind the one it stands in, after those opened there before it (`linkedFrom`)
(`WKNavigationActionIsForPageOfItsOwn`, `Window::openBehind`) with the link's own request, which says what site it came from; only http, https and file: do,
and not from a frame that may not open pages, or whose sandbox would go along with what it opens. `window.open` and `target=_blank` come to the front only when their opener is what the user is at. A page that
did not load, or whose process ended, has a heading and a sentence in the page's place (`Tab::Trouble`); Ctrl+R asks again. The engine's list stands at the entry of the page that was there when its process ended, and not at the one that its user was on the way to
(`WebBackForwardList::standAtPage`), so Ctrl+R loads that page, whatever process has been in the tab since. The tab keeps the navigation
that its own request began (`WKPageBeginLoad`, `WKPageBeginReload`, `WKPageBeginGoingTo`), and only the end of that one is the end of what the user asked for. Another place
in the page that is there (`#part`, an address that the page gave itself) is no load: the page's process says that the navigation got no loader (`WebPage::lookForLoaderOf`, `DidEndNavigationInPage`), and the tab hears `didSameDocumentNavigation` with that navigation.
No address decides that, for the page may change its own on the way. A step through the history is one of those that get no loader, and it has two traps. The page's process first asks the browser whether it
may go, and until the answer is there no loader has the number: `WebPage::keepNavigationFor` keeps it for the answer, so that no other load takes it and nobody calls it lost. And any load of the page in that time makes
the engine forget that it was to go anywhere, without a word. So the browser notes what the page did (`WebPageProxy::m_isPageThere`): that it went to the very item that was asked for (`pageGoesTo`, told by
`BackForwardGoToItem`) and that this one is an entry of the document that is there, or that its own address became the one that was asked for, whatever stands behind the `#`. Without that note the step was lost, and it is begun again like every other
request. Where the list stands afterwards decides nothing: a page may push an entry as soon as it hears that its user went back (`back-pushes`). A load that a link had begun in another process is put aside when the page has gone where its user wanted
(`putOtherLoadAside`, run `back-slow`). An item that the list has lost since is no way back: its address is loaded like one that was typed (`Tab::ask`, `forward-gone`). A second step counts from the
first while that one's page has not come (`Tab::itemToGoTo`, `WebBackForwardList::itemOneStepFrom`; `back-twice`). When it leads to the entry of the page that is there still, the user takes the first one back: that is a stop, and the page keeps all that it has
(`WKPageIsStillAt`; `back-forth`). Within one document the page may be on its way already, and it is told (`back-forth-in`). The engine's part of the series sees to it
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

## Data structures

- `Window::m_tabs`, `m_current`: at most `mostTabs` (100), of which pages may open `mostTabsForPages` (80); one more is refused with a sentence.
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

None of the system's by this program: what a page may reach is decided by the engine's launcher and the kernel ([[sub-webkit]]). Its own rule is that
nothing that a page says is shown as the browser's word: titles are cut to one line, an error's words stand in the page's place, and a page never moves
the browser's lines.

## Error paths

- No display: a line on the terminal, status 1. The compositor ends: the window waits `THYLA_TAP_RETURN_MS` for another one and keeps its pages meanwhile;
  without one it ends.
- A size for which there are no pixels, or a picture that is refused: that surface shows nothing any more and nobody else says so. A quarter of a second later,
  if the display has not closed the window by then, the window begins anew on another surface; after three failures within ten seconds of each other it ends
  (`Tile::surfaceFailed`).
- The display dies: whatever was held down goes up (`Event::Kind::AllUp`).
- A page's process ends: its tab says so and keeps its last address, the others go on. That stands there until the user does something, whatever the engine
  tells of the tab meanwhile. A process swap (`kWKProcessTerminationReasonRequestedByClient`) is no trouble.
- A page that needed more memory than it may have is ended, and its tab says that it was the memory (`kWKProcessTerminationReasonExceededMemoryLimit`).
- A sleeping page that does not come back has a trouble like any other load that failed.
- A file that breaks off, finds no room, or meets 1000 files of its name: its line says "Not saved" and why. A download that needs a name and password is refused.
- The clipboard does not answer within two seconds, refuses, or the text is too large: a notice; what was copied before is still there, and the keys that waited go on without the text.
- A navigation that fails before anything came: heading and words; one that fails later leaves what is there.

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
