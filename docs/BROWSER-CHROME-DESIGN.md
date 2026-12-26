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
| **network** (one) | **no root**, and four or five open directories | `/net`, `/etc/ssl/certs`, its own `/tmp`, the user's `lib/webkit` | cookies, https promises, cache, databases |
| **page** (one a tab; a new one when the tab goes to another site: WebKit's own rule, on by default) | **no root**, and one open directory: the fonts | the fonts | `CAP_JIT` if it was granted; channels to the two others |

Both are born without a root and keep the six refusals of such a birth for good (BROWSER-IPC-DESIGN 10.2): no child process, no code from a file, no
system console, no file-server session, no terminal, and an end with the browser. The network's process makes itself a root (`ProcessStart.h`): an empty
tree, `/webkit/network`, that was handed to it, and in its places there `/net`, the certificates, a directory for temporary files and the user's store.
Nothing is filtered, the rest does not exist. The first plan was a root that the browser builds and gives at birth (`SPAWN_EXT_ROOT`): less code in the
child, but then it may start processes, write on the console and outlive the browser. Why a child may be trusted to do it: before the first byte
from outside, and what it was not handed it cannot reach either way.

- Paths. The browser tells the network's process where each store lies, so the same path has to mean the same to both: `/webkit/store`, where the browser
  shows the user's `$HOME/lib/webkit` in its own namespace. A program that keeps nothing says so first (`keepNothing`), for no directory can be handed over later.
- Temporary files lie in `lib/webkit/tmp`, which the browser empties when it starts; without a store in a directory of their own under `/tmp`.
- The end. A browser waits for its network's process, five seconds at most (`endEngine`): that one writes what it still has when its channel closes, and would be
  killed with the browser.

**What they say.** A child that is given no other files gets its parent's three standard ones, and a browser that was started from a shell has the user's
terminal there, opened for reading and writing. A process without a root may do both with it (BROWSER-IPC-DESIGN 10): read the next password typed at the
shell, or write a false question for it. So neither child holds it. Their input is `/dev/null`; their words go into a pipe, and a thread of the browser shows them: line by line,
each cut to 400 characters of printable ASCII, behind the name and number of the process that said it, and no more than 256 KB from one process.

### 2.1 The fonts of a process without a root

A child without a root may take a directory it was handed as its root (`SYS_CHROOT` asks for the read right only), and keeps all six refusals.
The directory is `/lib/font` on the system disk, which is read-only for everybody, so "given whole" gives nothing. It is handed over at birth,
as descriptor 5: a directory cannot be offered on a channel (BROWSER-IPC-DESIGN 6.3). Which font stands for "monospace" is written in
fontconfig's files (`/etc/fonts`, the user's own), and the page's process can open none of them: the browser reads those that its fontconfig
names and sends their text in the page's start message (`WebProcessCreationParameters::fontRules`); the page's process gives it to fontconfig
from memory and then the fonts one by one, for fontconfig shortens `/` to an empty name and never looks into a root. Limit: fonts in another directory (`~/.fonts`) are not seen by pages.

Measured on Linux (2026-12-26, two of the port's test pages): the page's process opens fontconfig's files and the fonts, `/etc/localtime` (the time
zone, by ICU and libc) and `/dev/urandom`; no page data, no cache, no home but fontconfig's own places. To repeat on the device. What it can no
longer look up, it is given or asks the kernel for by a call:

| What | How |
|---|---|
| the environment (`/env` is a directory, so it has none) | words `NAME=VALUE` behind its arguments: `LANG`, `LC_*`, `TZ`, `JSC_*`, and no other of its user's |
| the time zone, when `TZ` is not set | the browser's, as `TZ` |
| the number of processors (`/ctl/sched`) | a word, `WTF_numberOfProcessorCores` |
| the machine's memory (`/ctl/memory`) | nothing: the engine then counts with 512 MB, which is the page's allowance (section 4) |
| random numbers | `getentropy` |

### 2.2 `file:` pages

WebKit has the network's process read `file:`, with its user's rights and for whichever page's process asks. It is told which paths each of them may name
(`AllowFileAccessFromWebProcess`: beside and below a local page, and what the user chose), and asks that of Blobs alone: for a `file:` address, and for a
file in a form's body, it relies on a sandbox that only Apple's ports have. So on every other port a page's process that was taken over reads any
file of its user, or sends it away in a form.

Here the network's process has no name for the user's files, and **the browser reads local pages** (`LocalFileReader`): a handler for `file:` under WebKit's own
rule for programs' schemes, without what makes such a scheme special. The rule is the browser's own list: beside and below a page that it was told to load, never
"/". The path is made plain before it is asked about and opened ("%2F.." is a separator to the file system and none to the address's parser). Regular files only, 256 MB at
most, read on a thread of its own. The network's process refuses every `file:` address, and a form's file that the browser did not name
(`NetworkConnectionToWebProcess::namesOnlyAllowedFiles`). Chosen files the browser keeps in mind for a page's process and tells with each connection between the two: upstream
says it once, and a process that has no connection yet, or a new network's process after a crash, knows nothing of it.

Seams for B-6e: a file to send must be a copy under the store, for the network's process can open no other; `File.lastModified` of a chosen file is unknown to the page's process; a
local file that the engine cannot show must not become a download (the browser copies it itself); one slow file server holds up all local pages (one reading thread).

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

How the page's process learns of it: descriptor 4 is the reading end of a pipe. The browser asks corvus on a thread of its own, for the window must not
wait for corvus, over a connection it opens for one question and closes (corvus has few places, and who holds the connection speaks for the browser), and
writes one byte: it may compile, or not. The page's process waits for the byte before JavaScriptCore starts, five seconds at most; without a yes the
interpreters run. A page's setting "no JIT for this site" (the address line's menu) = the browser does not ask, and says no.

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
- Downloads: the network's process writes under its own directory, and the BROWSER moves the finished file to where its user said, or to a cleaned name in
  `$HOME/downloads`. (Not a file that the browser opened: what a 9P server serves crosses on no channel.)
- Uploads: the browser opens the chosen file and hands the page a copy, not the user's file.

## 7. Proof

1. Deny paths, asked from INSIDE (a refused attempt is the only witness): `/bin/mycelium-probe` stands in the engine's place (`pagepaint --program`), so the
   engine's own launcher starts it as a page's and as the network's process. It asks for `/`, `/net`, `/srv/corvus`, `/proc/1`, `/home`, `/dev/cons`, `/env`,
   a program, a child process, a session with a file server of its own, the system's console, and for memory to compile in before the grant; it lists the
   descriptors it was born with; then it takes the fonts as its root and asks all of it again. The same program from the shell is the control and has to
   reach everything (`ls-webkit`). A role inside the engine was the first plan: a test's code in every browser, for no more than this shows.
2. The network's process, by the same program: born with its directories and no name; then it makes itself the root as the engine does and has `/`, `/net`, the
   certificates and a temporary file, and none of the rest. On a Linux host both processes make themselves such a root in a user namespace (`LinuxStandIns.cpp`), so every
   page test of the port runs in it.
3. A page that eats memory ends alone. A page that sends a thousand dialogs ends alone. The 25th page puts the oldest to sleep.
4. TLS from the network in a tile, a wrong certificate refused with words, over the test server and one public site.
5. The picture against the headless one: the page's rectangle in the tile is `WKPagePaint`'s, pixel for pixel.

## 8. Order of work

| Step | What | Needs |
|---|---|---|
| B-6a | the page's opens measured; fonts from a handed directory; `file:` only where the browser said | device |
| B-6b | the window over thyla_tap with one tab: paint, pointer, keys, address line | corona's landing |
| B-6c | roots of the two children, the grant by name, the probe role | kernel + corvus, audit |
| B-6d | tabs, sleeping ones, budgets, memory pressure | accounts on main |
| B-6e | dialogs, menus, find, downloads, clipboard, drag and drop | corona's clipboard |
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
