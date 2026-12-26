# Boosty's window: the browser, its tabs and what each process can name (B-6)

Status: 2026-12-26. Voted that day by the operator: the browser asks for a page's JIT (section 3, vote 238) and its pages
stand in a line of tabs inside its tile (section 5, vote 239). The rest is the design as it stands, to be corrected as it is
built. Built so far: nothing but what section 1 lists.
Follows BROWSER-DESIGN.md 8.3 (the roles) and BROWSER-IPC-DESIGN.md 10 (a child that can name nothing).
Exit of B-6: a page over TLS from the network in a tile; the page's process proven unable to open `/net`.

## 1. What is there already

- The engine: one program (`/webkit/webkit`), three roles told by argv[0]; `WKPagePaint` gives a page's pixels; the view client says what changed.
- The compositor's C client `usr/ports/sdl2/thylacine/thyla_tap.{h,c}`: a tile, its events, damage, title, resize, return after the compositor's death.
- `SPAWN_EXT_ROOT`: a child born with a directory as its root, or with none and six more refusals (no child processes, no code from files, no
  console, no file-server session, no terminal control, dies with its parent). Its mark can be taken off by nothing.
- `SYS_CAP_USE` works without a root: a capability granted to a process BY NAME is taken without a path.
- Measured: the JIT makes the loop page 25 times faster (21 ms against 527 ms, Linux, native round 23).

## 2. The processes

| Process | Born with | Can name | Holds |
|---|---|---|---|
| **browser** (`boosty`, one) | the user's namespace | as any program of the user | the tile, the profile's lock, the only copy of what a page may keep |
| **network** (one) | `SPAWN_EXT_ROOT` = a prepared directory | `/net`, `/etc/ssl/certs`, `/dev/null`, its own `lib/webkit` | cookies, https promises, cache, databases |
| **page** (one a tab; a new one when the tab goes to another site: WebKit's own rule, on by default) | **no root**, and one open directory: the fonts | the fonts | `CAP_JIT` if it was granted; channels to the two others |

The browser builds the network's root with binds in a namespace of its own and hands over the directory; nothing is filtered, the rest does not exist.

### 2.1 The fonts of a process without a root

A child without a root may take a directory it was handed as its root (`SYS_CHROOT` asks for the read right only), and keeps all six refusals.
The directory is `/lib/font` on the system disk, which is read-only for everybody, so "given whole" gives nothing. fontconfig gets its
configuration from memory (`FcConfigParseAndLoadFromMemory`) with `/` as its one directory, not from `/etc/fonts`.
Measured on Linux (2026-12-26, two of the port's test pages): the page's process opens fontconfig's files and the fonts, `/etc/localtime` (the time
zone, by ICU and libc) and `/dev/urandom`; no page data, no cache, no home but fontconfig's own places. So beside the fonts it needs the time zone told by the
browser (one word in its start message) and random numbers without a path (Pouch: look which way WTF takes on Thylacine). To repeat on the device.

### 2.2 `file:` pages

Today the network's process reads `file:` for ANY page's process, so a page that was taken over reads `cookies.db` of every site. With the root of section 2 it
could still name its own files. Rule: the network's process answers `file:` only from a directory HANDED to it for one page: the browser opens the
local page's directory, offers the handle on the channel (WebKit has the place for it: `SandboxExtension::Handle`, empty on every port but Apple's), and
the network's process reads below that handle, for the page's process it was given for. No path crosses. Everything else is refused before curl.

## 3. The JIT for a page that can name nothing

`CAP_JIT` is stripped at every fork (I-2, I-42), so the browser cannot hand it down. Today the page's process asks corvus itself, over `/srv/corvus`.

**The browser asks for it, and corvus grants it to the page's process by name** (operator vote 238). The browser says to corvus: "the
clearance `jit` for my child N". corvus knows the browser by its connection, asks the kernel whether N is that very process's living
child (`SYS_SRV_PEER_CHILD`), looks that it is the same user's, and registers the grant for N's stripes. The page's process, born with no
root, takes it with `SYS_CAP_USE` before JavaScriptCore makes its pool. CORVUS-DESIGN.md 5.7 has the contract and its reasons.

Not taken: the page's process asks for itself and gives up its names before the first byte of a page (no new call, but a process that has
a root keeps what the six rules of a birth without one take: it may start processes, open sessions with file servers of its own making,
write on the console, outlive the browser); and no JIT in pages (25 times slower on a loop, and no WebAssembly tiers). Chrome forks its page
processes from a warm one and closes the sandbox behind the start; Safari's web process has a JIT entitlement by signature. Both trust the
child's start-up code for a moment; this way does not.

A page's setting "no JIT for this site" (the address line's menu) = the browser does not ask: the pool stays empty, the interpreters run.

## 4. What one tab may take

- WebKit ends the BROWSER when it cannot make a thread, a semaphore or a channel. So limits stand before that and are ours: no more than **24 page processes**
  (tabs in the background beyond it are put to sleep: their process ends, the address and the scroll position stay, a click loads again).
- WebKit keeps processes of pages that were left, for the way back (`WebProcessCache`, back/forward cache). Both count, and go first.
- A page's process has a page budget of its own at birth (accounts, corona's landing). Past it `malloc` answers NULL, the process ends, the tab says so and offers
  to load again. The browser and the network's process are outside of it. Size: section 8 has the measurement.
- What a tab makes the BROWSER keep: messages waiting, dialogs, downloads asked for, its title and icon. An allowance per tab, counted in the channel's reader; past it the
  tab is ended, as for a wrong message.
- Memory running short: WTF's `memoryFootprint()` is 0 in our port. It reads the process's own account, so WebKit empties caches at half of the budget and
  drops the pages kept for the way back at three quarters.

## 5. The window

C++ over Pouch, for it links the engine's UI half; text and boxes with the engine's own Skia, so no second toolkit. A tile of Halcyon:

- a line of tabs, 28 px high however many there are, and below it one line with back, forward, reload or stop, the address, a mark for
  https and the menu (operator vote 239, on drawings). A page can be moved into a tile of its own; one browser process serves them all.
  Not taken: a list at the side (about 200 px of a tile that is often half a screen), and one page a tile with Halcyon's stack as the
  tab bar (32 px a page);
- type and colours from Halcyon's theme document, IBM Plex Sans, no colour of its own; focus and mode as Nora's roles say;
- the address line shows the site's name in full ink and the rest dimmed, never a scheme that is not there, and international names as Punycode when they mix scripts;
- `<select>`, context menu, find, dialogs (`alert`, `confirm`, `prompt`, the login question), "send the form again?", certificate refusals: drawn by the browser
  inside its own tile and ABOVE the page's rectangle, so that a page cannot draw one that crosses the line;
- one persistent store, private windows with ephemeral ones; the second browser of a user says at the top that it keeps nothing.

Keys first (Halcyon's rule): everything has a key, the pointer is the second way.

## 6. Clipboard, downloads, text

- The pasteboard is the browser's memory and any page's process may read it unasked. It moves to Halcyon's clipboard (corona's arc): a page reads only what the user
  pastes into it, writes only after the user's click or key.
- Downloads: the network's process writes to a file the BROWSER opened (offer and claim), named by the user or by a cleaned name in `$HOME/downloads`.
- Uploads: the browser opens the chosen file and hands the page a copy, not the user's file.

## 7. Proof

1. Deny paths, asked from INSIDE a page's process by a probe role of the same program (a refused attempt is the only witness): `/net`, `/srv/corvus`, `/proc/1`, `$HOME`, `/dev/cons`,
   a child process, a session with a server of its own, code from the fonts; and the same probe in an ordinary child, which reaches all of them.
2. The network's process: `$HOME/.ssh` and `/srv` are not there; `file:` for a page it was not told of is refused; the cookies' file through `file:` is refused.
3. A page that eats memory ends alone. A page that sends a thousand dialogs ends alone. The 25th page puts the oldest to sleep.
4. TLS from the network in a tile, a wrong certificate refused with words, over the test server and one public site.
5. The picture against the headless one: the page's rectangle in the tile is `WKPagePaint`'s, pixel for pixel.

## 8. Order of work

| Step | What | Needs |
|---|---|---|
| B-6a | the page's opens measured; fonts from a handed directory; `file:` by handle | device |
| B-6b | the window over thyla_tap with one tab: paint, pointer, keys, address line | corona's landing |
| B-6c | roots of the two children, the grant by name, the probe role | kernel + corvus, audit |
| B-6d | tabs, sleeping ones, budgets, memory pressure | accounts on main |
| B-6e | dialogs, menus, find, downloads, clipboard | corona's clipboard |
| B-6f | audit over all, manual section | |

Measurement of a page's memory (Linux on ARM, 1280 x 900, the highest use until the picture was written, 2026-12-26). "Own" = memory of the
process alone (RssAnon), MB; the program's own file pages are shared by all three processes:

| Page | page process | network | browser | threads of the page process |
|---|---|---|---|---|
| example.com | 8 | 6 | 13 | 7 |
| news.ycombinator.com | 10 | 6 | 13 | 7 |
| developer.mozilla.org (HTML) | 26 | 8 | 14 | 11 |
| our reach.html | 51 | 5 | 13 | 11 |
| github.com (a repository) | 67 | 23 | 14 | 11 |
| openstreetmap.org | 71 + 3 shared | 10 | 9 | 13 |
| wikipedia (an article) | 72 | 11 | 14 | 12 |
| bbc.com/news | 123 + 4 shared | 13 | 17 | 14 |

It is the use at the first complete picture: a page that stays open and is scrolled takes more (not measured). theguardian.com ended after 0.2 s at 7 MB: a refusal or a
consent page, not a figure. Defaults taken from it, to be changed when a session was measured: a page process may take 512 MB (four times the heaviest one) or a quarter
of what its user may use, whichever is less; 24 living page processes; a page in the background sleeps first when the user's memory runs short.
