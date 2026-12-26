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
  - usr/ports/webkit/tests/linux/window.html
  - usr/ports/webkit/tests/linux/second.html
  - usr/ports/webkit/tests/linux/windowtest.sh
audit: hard
guarded-by: []
validated-by: [prose]
locks: []
hazards: []
abis: []
design: [docs/BROWSER-CHROME-DESIGN.md]
created: 2026-12-26
updated: 2026-12-26
---

## Purpose

`boosty` is the browser that a user sees: a line of tabs, an address line and the page of the open tab, in one tile of Halcyon. The engine is WebKit
([[sub-webkit]]); this program is its client through the C interface and holds everything that is not a page. It is compiled inside WebKit's own build
(`Tools/Boosty/CMakeLists.txt` of the series takes the directory as `BOOSTY_DIR`), because all engine libraries are static and one program plays all roles:
as `WebKitWebProcess` or `WebKitNetworkProcess` in `argv[0]` it is a page's or the network's process and never opens a window, and under the name
`pagepaint` it is the program that paints a page without one, which the engine's tests use: they try the program that a user has.

## Contract

- `boosty [--private] [ADDRESS...]`: each address in a tab of its own; without one an empty tab with the address line in focus. `--private` keeps nothing
  that websites leave. It ends with 0 when its window is closed or its last tab is, 1 when there is no display, 2 for a wrong option.
- What is typed goes nowhere until it is an address (`destinationFor`): https by default, http for this machine and for numbers, `/` and `~` for files.
  Words that are no address get a sentence. No name is looked up and no search engine is asked to find out what was meant.
- The browser's own keys are taken before a page sees them (`Window::handleShortcut`), so no page can keep its user. A key whose going down the browser
  took does not go up in a page either (`m_ownKeys`).
- The address is the committed page's (`Tab::address`), or what the user asked for themselves while that is on its way. The sign beside it (a lock, or an
  open one) stands only for a page that is there (`Tab::isAwaited`).
- The registered part of a host is in full ink, whatever else has to be cut (`shownAddress`, `Window::paintAddress`); a name before an `@` is not shown;
  a name of mixed scripts is shown in Punycode (`WTF::URLHelpers::userVisibleURL`).
- A page's title and an error's words are one line without control characters, line separators and signs that turn the writing direction (`oneLine`).
- Colours come from `HALCYON_PALETTE` (`role=RRGGBB` lines), which Halcyon gives every program that it hosts.
- `Screen` hands out one picture at a time. It may be painted until `show()` gives it back with the rectangles that changed; each lies inside the picture.

## Mechanism

`Window` owns the tabs and one `Screen`. All that changes is united in a `Region` and painted once per turn of the loop (`schedulePaint`), at most 16
rectangles, more become their bounds. The two lines are drawn by `Ink`: boxes and signs with Skia, text with WebCore's own `FontCascade`, so that they have
the fonts that pages have. The page's part is `WKPagePaint` straight into the picture, 62 lines below its top.

`Tab` is one `WKView` with its clients. A link that is clicked with the middle button or with Control opens behind the one it stands in
(`WKNavigationActionIsForPageOfItsOwn`, `Window::openBehind`); `window.open` and `target=_blank` come to the front only when their opener is there. A page
that did not load, or whose process ended, has a heading and a sentence in the page's place (`Tab::Trouble`); Ctrl+R asks again.

`TileScreen` is the picture in a tile, through the C client that SDL has as well (`thyla_tap.c`). `PaperScreen` stands in for it on a Linux machine: it reads
steps (keys, clicks, a size) and copies to its paper only the rectangles that it was told of, so a change that was not told of is seen.

## Data structures

- `Window::m_tabs`, `m_current`: at most `mostTabs` (24); the 25th is refused with a sentence.
- `Tab::m_requested`: what the user asked for and what has not come; empty as soon as a page is committed.
- `LineEdit`: a text, a caret and the other end of the selection, moved by whole characters as people see them.
- `Tile::m_offer`, `m_isTakingOffer`: the size that the compositor wants last, and whether one is being taken. While either is there, an offer of the
  picture's old size is an offer too, not a wish to have the picture again.

## Concurrency

Everything but the surface is the main thread's. The tile's queue makes all calls that wait for the compositor (`present`, `reweave`, `title`, `close`),
one after the other; the reader's thread only reads events and hands them to the main thread. The pixels are written by whoever has the picture: the main
thread between `pictureIsHere` and `show`, the queue otherwise. The reader ends before the surface is closed, for it reads through it.
What crosses between them is a value or a copy: a WTF `CString` counts its users for one thread only, so the title goes to the queue as an `isolatedCopy()`.

## Invariants enforced

None of the system's by this program: what a page may reach is decided by the engine's launcher and the kernel ([[sub-webkit]]). Its own rule is that
nothing that a page says is shown as the browser's word: titles are cut to one line, an error's words stand in the page's place, and a page never moves
the browser's lines.

## Error paths

- No display: a line on the terminal, status 1. The compositor ends: the window waits `THYLA_TAP_RETURN_MS` for another one and keeps its pages meanwhile;
  without one it ends.
- A page's process ends: its tab says so, the others go on. A process swap (`kWKProcessTerminationReasonRequestedByClient`) is no trouble.
- A navigation that fails before anything came: heading and words; one that fails later leaves what is there.

## Performance

Not measured on Thylacine. A turn paints what changed and nothing else; the picture is presented by the queue, so a slow compositor holds up no page.

## Prosecution

- A page that wants to be taken for another: does any text of its own reach the address line (it must not), or stay long enough in the site's part to push the
  registered name out of sight? Does the sign stand while its page is not there?
- Every rectangle that reaches `show` must lie in the picture (`PaperScreen` asserts it) and every changed point in one of them (the step `whole`).
- A picture that is used after it was given back or after the surface went: `m_isPictureOut`, `takePicture`.
- A tab that closes from inside one of its page's own calls (`tabAsksToClose` waits for the next turn).

## Seams

- No menu, dialogs, search in a page, `<select>` lists, context menu, clipboard, drag and drop, downloads or sleeping tabs yet; a form is not sent a second time. Order and
  shape: `docs/BROWSER-CHROME-DESIGN.md`.
- The tile's client has no call for the pointer's shape.

## Caveats

- `TileScreen.cpp` is compiled for Thylacine only, so a Linux build says nothing about it.

## Provenance

Written 2026-12-26 for B-6b; votes 239 (a line of tabs) and 237 (the CPU paints).
