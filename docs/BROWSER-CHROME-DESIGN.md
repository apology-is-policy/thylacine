# Boosty's window: the browser, its tabs and what each process can name (B-6)

On 2026-12-26 the operator approved the browser asking for a page's JIT (section 3, vote 238) and the line of tabs in its tile (section 5, vote 239).
On 2026-12-31 vote 247 approved starting a confined child in a directory and mounting a joined directory with all its members.
This design follows BROWSER-DESIGN.md 8.3 and BROWSER-IPC-DESIGN.md 10.
As of 2026-12-30 the tabs branch combines the window, the two confined
child roles and the B-6d and B-6e additions described below in source. Section 7 sets out what remains to be demonstrated on the device.
Exit of B-6: a page over TLS from the network in a tile; the page's process proven unable to open `/net`.

## 1. What is there already

- Images built with the browser install `/webkit/boosty`. The browser, page and network roles share that program, selected by `argv[0]`.
  `/webkit/bin/boosty` is a link to it in a directory of the shell's search list. The `pagepaint` link selects the headless client. `WKPagePaint` gives a page's pixels and the view client says what changed.
- The compositor's C client `usr/ports/sdl2/thylacine/thyla_tap.{h,c}`: a tile, its events, damage, title, resize, return after the compositor's death.
- `SPAWN_EXT_ROOT` with `SPAWN_ROOT_CONFINED` gives a child a directory as its root and confines it before its first instruction.
  A kernel that does not know the flag refuses the spawn. The browser never retries with less confinement.
- `SYS_CAP_USE` takes a grant made to a process by name without looking up a path.
- Measured: the JIT makes the loop page 25 times faster (21 ms against 527 ms, Linux, native round 23).

## 2. The processes

| Process | Born with | Can name | Holds |
|---|---|---|---|
| **browser** (`boosty`, one) | the user's namespace | as any program of the user | the tile, the profile lock when keeping data, the rules for what a page may keep |
| **network** (one) | confined in `/webkit/network`, `CAP_CSPRNG_READ` | `/net`, `/etc/ssl/certs`, its own `/tmp` and, when available, `/webkit/store` | cookies, HTTPS promises, cache, databases |
| **page** (normally one per tab) | confined in `/lib/font`, `CAP_CSPRNG_READ` | the fonts | `CAP_JIT` if granted and channels to the other two roles |

Changing sites normally gives a tab a new process. Pages that retain access to each other's windows through a live opener
can share one process (section 2.2). Its end can affect both tabs.

The browser passes just one capability to both children at birth. The kernel intersects the spawn mask with the browser's own capabilities.
Login gives `CAP_CSPRNG_READ` to the user's shell. The page's process may take a separate JIT grant later (section 3).

Both children keep the six restrictions of BROWSER-IPC-DESIGN 10.2. They cannot start processes, load code from files, write to the system
console, attach a file server or control a terminal. They die with the browser. The browser holds each root open through the spawn.
The kernel takes the root from the spawn record. Neither child receives any directory descriptor at birth or later. The copied mount
table can retain entries elsewhere on the same device, and a second directory could give the child a path to them.

The browser prepares `/webkit/network` in its own namespace before starting the network process. It covers only empty directories
because the child can unmount what it finds there. Each `MREPL` places the whole source directory at the corresponding name in that tree.
The sources are `/net`, the joined `/etc/ssl/certs`, the browser's chosen temporary directory and, only for a persistent profile, `/webkit/store`.
Without a store the baked directory stays empty and the child receives no `WEBKIT_STORE` word.
The main thread reuses the completed tree on network restarts. A failed setup starts no child. A retry replaces the mounts from the beginning.

- The browser supplies the paths of the network process's stores. Both processes see `$HOME/lib/webkit/kept` at `/webkit/store`
  when the persistent store is available. The browser keeps `lock` and its own databases (`own`) outside the directories it hands
  over. A private launch calls `keepNothing` before the first store lookup and skips the lock.
- The network process sees its temporary directory at `/tmp`. The browser tries `$HOME/lib/webkit/tmp` and numbered alternatives
  when it has a persistent store. It can also make a fresh directory under `/tmp`. Clearing old directories at startup has a
  two-second budget. A directory that cannot be cleared is skipped.
  Only the browser holding the store lock may use the remaining time to remove the old Alt-Svc
  list and its temporary files. It opens each directory without following links. The browser
  no longer uses Alt-Svc.
- The browser avoids opening, creating or deleting files by name inside a directory while the network process has it.
  Otherwise a link placed there could lead the browser into the rest of the user's namespace. Cleanup follows no links.
- On shutdown `endEngine` closes the channels to the network process. The network process has a five-second grace period to
  finish writing after its channel closes. The browser waits up to fifteen seconds for outstanding child exits. Only if all
  have exited does it try to clear the temporary directory, with a separate two-second budget. A later launch can resume cleanup.
  After storage closes and the engine finalizes its sessions, helpers exit directly. Their worker
  threads can still use libraries whose global cleanup requires all other threads to have stopped.
  A helper may lose buffered diagnostic output. The browser itself still returns normally.

**What they say.** A child that is given no other files gets its parent's three standard ones, and a browser that was started from a shell has the user's
terminal there, opened for reading and writing. Even a confined process could use such a descriptor (BROWSER-IPC-DESIGN 10): read the next password typed at the
shell, or write a false question for it. So neither child holds it. Their input is `/dev/null`; their words go into a pipe, and a thread of the browser shows them: line by line,
each cut to 400 characters of printable ASCII, behind the name and number of the process that said it, and no more than 256 KB from one process.

### 2.1 The fonts of a page

The page starts in `/lib/font`. Its root keeps the whole union, with the pool's files ahead of the system disk's.
The pool's directory belongs to the system identity and has mode 0755. This mode prevents a page from adding fonts for other users.
A root does not retain the access rights of the descriptor used to select it.

Which font stands for "monospace" is written in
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
| the machine's memory (`/ctl/memory`) | WTF uses the process account when available (section 4). |
| random numbers | `CAP_CSPRNG_READ` allows `SYS_GETRANDOM` in both children. JavaScriptCore uses `getentropy` when creating its VM and OpenSSL seeds through `getrandom` in the network process. |

### 2.2 `file:` pages

The network's process has no name for the user's files, and **the browser reads local pages** (`LocalFileReader`): a handler for `file:` under WebKit's own
rule for programs' schemes, without what makes such a scheme special.

**Whose files it reads is a rule of our own** (`LocalPlace`). WebKit has several lists of the addresses that a page's process may name: the directories of the pages it was told
to load, the items of the tab's history, what the tab showed before. The first
plan here asked them, and a process that was taken over could write itself into two of them (review of 2026-12-26). They stay what they are, a rule for
the addresses in messages, and give nothing. Instead:

- A page's process has one place or none: the directory of the first local page that the browser has it show, with what lies below. It never changes to another.
- Only the browser gives it: when the user types or opens a local address, when a command names one, and on the way back in the history. The leave is for one load
  and its very address. It serves once, and the next load, whatever it is, ends it: a website that comes after it in the tab cannot send the user back to that page.
- A place is as wide as the page's that was asked for. When the browser itself asks, a process whose place is another one is not used, also when that place would hold the
  page; nor is one whose first page could not be loaded. A link to a page below stays in the process, as wide as it is.
- A Blob's address proves nothing: it says what the process wrote that made it. A process that has a place shows a Blob only when it asks for its own, or had it
  before. Any other gets a new process without a place.
- A process that has run a website never gets one, and one that has a place never runs a website. A tab that goes from the one to the other, or from a local page in one
  directory to one in another, gets a new process.
- After a navigation decision the browser records a file approval for the asking process only within that process's place.
- The place is never "/". A page that lies in the root itself has itself alone.
- Whatever a page asks for (a file, a way, a new tab, an item of the history) is compared with this place. A question for anything else gets no answer, and nobody is ended for a
  link that leads nowhere. A page that says it already shows such a file, or begins to load it, is ended: no honest one does.
- The browser refuses `file:` reads of `$HOME/lib/webkit`, `/webkit/store`, `/webkit/network` and their descendants.
  This applies before setup, through a restart and when the browser keeps nothing.

**An item of the tab's history belongs to one process** (`WebBackForwardListItem`): to the one that made it, or that the browser has chosen since to show it. The list lies in
the browser, but what stands in it was written by the pages' processes, each about any item that it could number. That was enough to put a website's words into a local
page's process: as an address, as a number that makes two pages one document, or as a Blob (second review, 2026-12-26). So where a local page is on either side:

- Only the process that an item belongs to changes it, goes to it by a message, clears its frames or gives them other numbers.
- Every other one hears the item's number and nothing more: not where it leads, not what stood in the forms there, nor what the page kept with it. When a page asks for
  the way back, the browser puts the address in itself. The same holds for a local address that the user types while a website is open: the website's process is asked
  whether its page may be left, and hears no address.
- The number of an item, and of each frame in it, is given once. With one number for two items the browser would look at the one and hand out the other (third review, 2026-12-27).
- A process never shows an item that belongs to another. The browser gives it to the process that it chooses, and that one loads the address as a page of its own.
  When the load comes to nothing the item goes back as it was, whatever was written meanwhile. Between two websites, what its former page wrote after it was given away is in it; beside a local page nothing is written into an item that was given away.
- The numbers of loads can be guessed, and every process says what became of "its" load. So a process is heard only about a load of its own, in its own main frame, and not
  about one whose item is closed to it. What it says of any other counts as said without a number (fourth review, 2026-12-28).
- A suspended page keeps its load records until it closes. A process can already be working on another page of the tab by then.
  The browser retires records by process and page together, leaving the awaited load to finish separately. A restored loader that
  takes a new navigation number reports the end of the old one.
- At the first policy question the browser keeps its own request and load number, including the method, body, headers and fragment.
  HTTP can become HTTPS on the same host with the corresponding port. Local files, supplied content, history traversal and reload keep their own rules.
  For HTTP and HTTPS the browser marks the request as a main page and sets its first party to the address after any upgrade.
  A typed address leaves the site relationship for the receiving loader to determine.
  A link opened in a background tab must be a GET without a body, for HTTP, HTTPS or a file. The browser compares the destination with the tab's
  committed page, even while a new page is loading. If either address lacks a website or the two sites differ, the copy is cross-site.
  A match keeps the original disposition. For Fetch Metadata the browser identifies a background link by its source frame's
  confirmed website origin. A retry or a replacement tab keeps that source. Only direct input gets the typed address treatment.
  At the first question for any browser-initiated load, the browser clears the download attribute, owner permissions policy, client redirect history source and private click measurement.
  This includes history, reload, local files and supplied content. Their requests still follow their own rules.
  Later HTTP and HTTPS questions keep the number within the same registrable domain. A server redirect can take it across sites after the initial question.
- Ctrl+R keeps the source of the displayed visit, even after its process ends. Back and Forward use the selected visit.
  When a site opens another tab, the browser checks where the link came from in the opening tab.
  A typed address reports `Sec-Fetch-Site: none` throughout its first load. The saved visit stays direct only
  while redirects keep it within the same registrable domain.
  A link that leaves its site and returns counts as cross-site on the first load and on reload.
  This holds in the same tab and in a new one, even when a redirect moves the load to another process.
  The browser keeps any earlier restriction on SameSite cookies. If the source is missing, it assumes a cross-site request.
  Stopping a load leaves the displayed visit alone. Entering the address again starts a new visit with direct input.
- A page that puts itself in the place of another one (`location.replace`) gets that one's item and nothing that stood in it. Its own state is what it writes first, the frames
  of the page before are gone with that, and the other addresses of that page stay with the process they belong to.
- The page's own item is what travels, never a frame's: a frame of a local page may be a website.
- When a tab goes from a local page to another process, or comes from one, what the old page still wanted of the history is dropped, and no page takes the place of one that
  it was not told of.

**Website origins and the HTTP cache.** An HTTP or HTTPS origin must have a host and give back the same scheme, host and port when parsed as an address.
A dot at the end of a website's host stays in its site name. The browser uses the same suffix rules on either spelling.
For example, `a.example.com.` belongs to `example.com.`, which is a separate site from `example.com`.
The browser keeps network responses on disk under the top website's registrable domain. A page without a website on top skips the disk cache.
Cross-site prefetching is off. A website can clear its partition with `Clear-Site-Data: "cache"`. An embedded origin can only clear its own responses in that partition. This covers responses still waiting to be written.
Clears of one partition have one pass in progress and at most one waiting. Requests that arrive during the first pass share the next one.
Only a top website can request the whole partition. Other callers contribute their own origins.
User clears also cover queued writes. An answer still in progress, including a revalidation, can be stored after a clear.
For two hosts, requests, redirects and downloads compare the complete registrable domains in both directions.
For a main page the browser looks up an HTTPS upgrade only when the current address and its first party have hosts in the same site.
After a redirect the network task uses the partition of the request that continues.

**What a page keeps goes by its origin, and all local pages have one: `file://`.** So what a page keeps that is no website's belongs to its process: session and local storage, databases, caches, locks and channels to other pages work, they lie in memory
(64 MB at most, see below), and they are gone with the process. Nothing of it is written to the disk. A website's frame in a local page is kept likewise. What this costs: two tabs with
pages of one directory do not see each other's stores, and a local page that wants to remember something for the next day has no place for it.

**What lies in memory has one limit for each page's site.** The engine's quota was made for the disk: it asks how large the files are, finds none for what lies in memory, and grants
the whole amount again. So a page could fill the network's process, which serves every page. Now 64 MB are the limit for all that is kept in memory below one page's site, its frames'
stores included: local and session storage, databases and caches, counted by their real size with something added for each entry. It holds for local pages, and for websites when a browser
keeps nothing (`--private`, or a second browser of the same user). A website that keeps its things on the disk has the disk's quota, and its session storage, which never goes there, has this one.
A Cache Storage replacement keeps the entry's identifier, storage key and position. The new request and response replace the old pair.
The new response's `Vary` names select values from the new request. Cache Storage counts that pair, including integrity text.
A replacement in memory must fit alongside the previous entry until the write completes.
On disk the previous size is credited. The names of caches and their open indexes use the site's 64 MiB memory allowance even with disk storage.
Each origin can have up to 1024 caches, including deleted caches that still have live handles. At that limit an additional name returns `QuotaExceededError`. Existing names still open.
A longer list from an older profile can still be read and shortened. Disk caches and background fetch stores share four serial queues per network process.
A record can vary on at most 256 header names. The browser counts each saved list of names and values.
If an existing cache index does not fit, opening it returns `QuotaExceededError` and preserves the saved records. A later open can try again.
The browser checks cache sizes one cache at a time. Opening stops at the first entry that exceeds the available memory and checks again before publishing the index.
When measuring room for an index or refusing a save, the browser remembers the remaining space for ten times the time spent counting, up to one second.
Smaller saves can still fit. Deleting a record or releasing a cache's storage lets the next save ask immediately. Other stores may wait for that interval to expire.
A cache lookup can ask for all records. Otherwise the network process checks the request URL, as it does for writes and record deletions.
A read that returns no records counts as a miss.
The browser replaces the cache list only after writing and flushing its complete replacement. Removing the last name leaves an empty list for site data clearing. An unreadable or incomplete list stops initialization.
If there is no room for a new list, a site can still delete individual entries but cannot remove a cache by name.
After a successful first read of the list, the browser schedules cleanup of unlisted cache directories with names in the format it generates.
Listing names and deleting a cache do not require opening its index. Writes and record deletes run in arrival order within each cache.
The page process queues changes for pages and workers. It sends one change per cache at a time, up to 16 MiB together, or a larger one alone.
On an established connection a worker can send a cache read or change even while its host page is busy.
The page process has one serial queue for these replies. The first change for a free cache goes next. If it needs more room, it waits for earlier changes to finish.
Reads have their own allowance. A page process sends at most 64 reads at once, up to 16 MiB of requests together or one larger request alone.
The network process allows one cache read per site at a time. Frames and other ports share the site used for memory accounting.
Origin managers take turns. Opening an index and measuring a cache each take a turn if they need a disk scan. A lookup can open a cache within its turn.
Each disk read can wait behind one read from each other site on that queue. A single read can cover an entire cache.
Deletions use the disk queues without taking a read turn, so reads can wait behind a batch of deletions, including cleanup at startup.
`Cache.keys()` asks for headers alone. Only the request waits. The browser looks up matching entries when the request reaches the front.
If the page deletes an entry before waiting for its read to finish, the read can miss that entry.
Each answer can still include all matching bodies at once. The request limits do not bound the size of that response.
The read window limits requests in flight. If a page keeps asking without taking its answers, replies can accumulate as fast as the disk supplies them.
Removing a name takes effect immediately. Existing handles still work.
An open already underway can finish with its own handle. The browser waits for outstanding work and the last handle before freeing the removed cache.
While a page or worker of that origin is still opening a cache, the removed cache still counts toward quota, so a save refused with `QuotaExceededError` can succeed on retry after the open finishes.
The site can keep 64 MiB in memory. Each page process connection has separate 64 MiB input allowances for reads and changes.
One read or change can take its allowance over the limit. The network process accepts at most 1024 outstanding reads per connection.
Each connection has a separate 64 MiB for cache opens, counting 256 bytes plus the name for each outstanding request.
That allowance counts each input once through completion. Encoding a write can hold up to three copies. A replacement reads only the old request metadata. The disk queue removes the old body file by name. A reader that already opened it keeps the complete old response.
An inline replacement leaves no separate body file. If a body is incomplete, a read misses and a new save can replace it.
If an indexed entry has lost its header, a save keeps the entry's identity and uses the new request. Only the indexed size counts toward the replacement.
A batch with a failed write reports an error. Successful entries remain available. A failed entry leaves the index and releases its charge when its file is gone.
If a replacement fails and the record file may still exist, the index keeps the previous key, headers and charge. A read still requires a complete response.
The disk queue tries to delete both files on failure. Scans remove separate bodies left beside an inline record or without a record.
An unreadable record is left alone until the cache is removed. Removing the cache includes files outside its index.
A cache can have up to 1024 waiting changes.
A full queue or a full allowance returns `QuotaExceededError` to the page. The network process uses the same read queue for its own lookups.
At 1024 waiting internal requests for one origin, another such lookup returns a miss and the load can use the network.
After the last reference, the browser waits for outstanding opens and changes, then drops the index and any in-memory records if the cache is still unused.
A disk cache keeps its files. The next page can reopen the cache on its first read, write or record deletion.
A site's quota entry lasts until its last origin manager goes away.
Standalone Blobs and the number of origins remain outside this count.

**Whose stores a process may open** is asked by site, and an old policy had made that question empty. The C interface of WebKit begins with an old policy for storage: a website in a
frame uses what it keeps as a page of its own, and while that policy holds, the network's process asks nobody whose local storage it opens, so every page's process could read every
website's. Boosty has the modern policy, in which such a frame keeps its things apart for each page around it, and the question is asked whatever the policy says. A
frame gives the process around it no right to its site: a process has the sites that its tabs have gone to.

So it matters who decides which process goes where. WebKit asks the address that a page has, and for a step in the history the process that showed the entry last, and both are what
a process has written: a page that called itself another website's, or wrote that one's address into its own entry and went back, had that website's page brought into its own
process. And one that was sent on by a server on its way (a redirect) had the rights of both sites from then on. Now **a process is for one website**, the first that the browser sends it to:

- Another website gets another process, also where a server sends the load on. That costs the start of a process for each redirect to another site.
- What a process says of an address that it was not sent to is not believed: the browser shows `about:blank` in that place. Nobody is ended for it, because an honest page does it too: a frame
  of another site may write into a window that it has opened. Only a page that says it has come from such an address ends its process.
- Pages that hold each other's window (`window.open`, `opener`) have to stay in one process as long as the engine has no frames in processes of their own. They are the exception, and what it costs has to be said
  plainly: a process that was taken over and may open a window can bring any website into it, and gets what that one keeps. An address that the user types parts such windows.
- A window that another page opens hears the address of its opener only when its own process may know it: a website does not learn the path of the local page that opened it.

**Shared workers need a website on top.** A local page or a top page with an opaque origin, including one sandboxed by its own content security policy,
gets an error event. A frame with an opaque origin under a website can still use a shared worker if the engine permits it.

**Worker processes.** Workers can run with a page of their site. Each browser pool also allows four processes just for workers.
A slot stays occupied for ten seconds after the process exits. An eligible page can still host a worker when all four places are taken.
A request that needs a new process can fail under pressure. The browser delays up to four answers by one second and answers further requests immediately.
After two attempts without a host, a shared worker reports an error. A service worker installation fails or a fetch falls back to the network.
If activation has no host, waiting fetches use the network. The next event that needs activation tries again with two attempts.
Only one attempt sequence runs at a time. A message sent to a service worker with no available host is dropped.
Once the server creates an installing worker, installation can finish even if the page or worker that requested it goes away.
When a service worker awaits its own registration's `update()`, it can see the new `installing` worker as soon as the promise resolves.
A late reply cannot restore a worker that the registration has already cleared or moved to waiting.
When the host stops during installation, that installation fails and the next job for the same scope can proceed.
Dedicated worker processes stay out of the page process cache. A shared worker host with no objects starts its five-second idle timer.
When a network process stops, its dedicated hosts release both kinds of workers. An unused shared worker host is released if its connection is declined.
A service worker host without a client gets a check after ten seconds. An installation has up to 60 seconds after the last client leaves
or after the host starts with no client. A returning client cancels the deadline.
A pending save question or an active download keeps its service worker from being retired as idle.
The user can decline or cancel to release it. This uses the existing worker places.

A service worker can send a message port to a page while it is still loading. Once the new page registers, it can answer through that port.
The network process records the destination when it delivers the message. Closing the channel retires the record.

**Service workers are for websites alone.** They run in a process without a page, and the engine chose that process by a number which the page's process had sent along. A local page's process that ran a website's worker
would have had both. Now the browser takes only a process that is for that one website, or a new one. A worker's registration below a local page, also by a website in a frame there, is refused with an
error that the page hears. And whatever a process says of a worker (its script, what it answers, that it is done) counts only for the workers of its own site: before, a page's process could hand in the script of
another website's worker, which would have been kept.

**What a request carries is asked about before it is read.** A form's body can name a Blob, and the network's process puts the Blob's bytes in its place. It asks now, before that, whether the Blob may go to where the
request goes; a load that names another one's fails.

**Two things a page's process is told without asking.** WebKit shares one table of visited addresses with every page's process, as hashes of 32 bits, and a process that holds a hash can try
any path against it. The browser takes no address into it from a process that has a place; that process remembers its own, so links between local pages change their colour while it lives. And
the directories of the media cache and of the media keys, with their salt, lie below the user's home and would name the user: a page's process is told empty ones, and opens no file. **What stays open:** a website's process that is taken over can try the addresses of other WEBSITES in
that table, and learns which its user has visited. Boosty's tabs have a table each, so a visit in one tab colours no link in another, and a process
learns of its own tab at most.

Between two websites the history keeps WebKit's own rules. The addresses that a page gives itself (`pushState`) are one document and go along together.

The path is made plain before it is asked about and opened ("%2F.." is a separator to the file system and none to the address's parser). Regular files only, 256 MB at
most (16 MB while a page waits for the answer), read on a thread of its own. Every question has a weight, its address and what comes with it, also one that will be
refused: while 16 MB are under way to a process nothing more is read for it, and a process with more than 64 MB of waiting questions is ended. The network's process refuses every `file:` address, makes no Blob of a file
that the browser did not name, and refuses a form's file likewise (`NetworkConnectionToWebProcess::namesOnlyAllowedFiles`). Chosen files the browser keeps in mind for a page's process and tells with each connection between the two, so
a process that had no connection yet, and a new network's process after a crash, know of them too.
Each chosen copy has a directory named with 128 random bits. A form may name at most 1000 files,
including repetitions. The browser compares paths exactly. To renew permission it must itself have
begun the load of this entry at its address, the main frame's own saved form must hold the file, and
the browser must remember sending it to that site. Only a process chosen for that site gets the grant.
A restored child frame that lacks permission skips the whole submission and leaves the parent running.

What the browser clears away under `tmp` and in `/tmp` it reaches through the open directory, name by name, and it follows no link: the network's process of a browser that
was killed may still be writing there. This takes two seconds at most, for the window waits; the next browser goes on with it.

`usr/ports/webkit/tests/linux/takentest.sh` asks as a taken-over process would. `walktest.sh` has a browser without a window whose user goes back and forth, reloads, restores and
loses pages, between honest pages and with websites that were taken over; after each step it says what the address line shows and whose files may be read. A second engine
writes down each message to a website's process that names a local file. `plant.py` takes each wall
back to show that the question would be seen to succeed. `placetest.sh` asks `LocalPlace` directly, with a table of addresses.

Limits, known and kept:

- A website in a frame of a local page runs in that page's process, so it shares the place: WebKit swaps processes for a tab, not for a frame. One reason
  more to open a saved page from a directory of its own.
- A website that opens a window and keeps a hold on it (`window.open` with an opener) shares its process with whatever that window shows next, and so does a frame with the page
  around it. Whoever takes that process over reads both. Only a process for each site would end that; WebKit has the beginnings of it, switched off.
- A page can load parts of itself from any website, with the cookies that this website lets go along. That its scripts cannot read the answer is up to the page's own process.
- A page that lies directly in the user's home has the home as its place.
- A link from a local page out of its directory does nothing. The user can type the address.
- A symbolic link beside a local page is followed wherever it leads: whoever made it could have copied the file.
- A website's process learns that something lies beside it in the tab's history, and how many steps it is away.

Section 6 describes the shared directory for copies of files. `File.lastModified` of a chosen file is unknown to the page
process. An undisplayable local file stays local. One slow file server can hold up all local pages on the single reader thread.

## 3. The JIT for a confined page

`CAP_JIT` is stripped at every fork (I-2, I-42), so the browser cannot hand it down. Before B-6 the page's process asked corvus itself over `/srv/corvus`.

**The browser asks for it, and corvus grants it to the page's process by name** (operator vote 238). The browser says to corvus: "the
clearance `jit` for my child N". corvus knows the browser by its connection, asks the kernel whether N is that very process's living
child (`SYS_SRV_PEER_CHILD`), looks that it is the same user's, and registers the grant for N's stripes. The page takes it with `SYS_CAP_USE` before JavaScriptCore makes its pool.
CORVUS-DESIGN.md 5.7 has the contract and its reasons.

The page has no path to `/srv/corvus` from the fonts' directory. The browser asks on its behalf so confinement holds from the first instruction.
Running without the grant still allows interpreted scripts.

How the page's process learns of it: descriptor 4 is the reading end of a pipe. The browser asks corvus on a thread of its own, for the window must not
wait for corvus, over a connection it opens for one question and closes (corvus has few places, and who holds the connection speaks for the browser), and
writes one byte: it may compile, or not. The page's process waits for the byte before JavaScriptCore starts, five seconds at most; without a yes the
interpreters run. A future option in the address line's menu would turn off the JIT for one site by withholding the request and answering no.

## 4. What one tab may take

The window admits up to 100 tabs. Once there are 80 in total, the remaining places are reserved for the user.
The process count is separate. A process can serve multiple tabs, and WebKit can retain processes for pages the user has left.

- Above **24 page processes**, `Window::makeRoom` releases cached pages and then puts eligible background tabs to sleep,
  least recently seen first. It ends the process and keeps the address and name. Selecting the tab reloads its page
  and restores the scroll position. State held only by scripts is lost.
- `Tab::maySleep` excludes a visible, empty, sleeping or failed tab, a tab with a question or pending user request,
  audio, user edits, a drop, a chosen file or a copy in progress, and a page that answered a form. Only HTTP, HTTPS
  and file addresses qualify. Other loads have 30 seconds from commit or last sight. `Window::nextToSleep` also
  excludes processes shared by tabs. At 30 page processes with no candidate `addTab` refuses a new tab.
- When less than an eighth of the user's or machine's allowance remains, the window makes room even below the target.
  It checks again after a second under pressure, or after five seconds if no tab qualifies.
- Patch 0013 limits dedicated worker processes to four per pool and counts exits for ten seconds. These processes
  are excluded from the window's page count. Each has a quarter of one page's memory budget in patch 0015.
- On Thylacine the launcher creates a memory account for each page process. The budget is 512 MiB or a quarter
  of the user's allowance, whichever is less (section 8). The browser and network process remain outside the page account.
  WTF reads the footprint and limit from the account. The pressure handler watches kernel events and the engine
  can release cached data. The launcher's monitor ends with the process. It does not start when
  fewer than 16 loop slots remain. A final query checks for critical pressure within one thirty-second
  of the account's own limit. The diagnosis also covers the second after observed recovery because
  memory can return before IPC closes. A page list choice and keys sent to the page, including repeats,
  protect the tab from sleep except Page Up, Page Down, Home, End, Left, Right, Escape, function keys,
  modifiers, copy and select all. Ordinary clicks alone have no editable hit result and do not count.
- All tabs share a network process. HTTP and WebSockets together get 128 transfers and six
  per host and port by default. Ordinary work gets 120 and five, up to 32 per page process
  and 48 per tab across its frames. Service and shared workers together get 48, including
  background fetches. Pending downloads retain their places. The browser can use the remaining
  places for a navigation it requested or a link following a press in the page. After half a
  second in the queue the tab shows “Waiting for a connection.” Other pages can still wait for
  resources from a host where five ordinary requests are busy.
  A page or worker that asks for a resource synchronously can be the only one able to
  release those five places. It tries the usual places first. Each kind of caller can
  use one extra place per host and port, per sender and per tab, up to two each across
  all tabs. The two kinds have separate places because a worker needs the main thread
  of its page to pass on data. This brings the default ceilings to 132 transfers and
  eight per host and port. If both choices are busy, the caller waits in the same
  bounded queue. A worker still receives data in bounded batches.
  If a service worker needs the network to answer a waiting worker, its requests
  can use the same worker allowance while the answer is pending. This includes
  a request already in the queue when the worker starts waiting.
  When a page resumes reading a response that stays open, it gets the bytes
  already waiting for it, even if the server or worker sends nothing more.
  WebSockets waiting to connect share the stream thread with open sockets. One server that
  takes a long time to accept a connection no longer makes other sockets await its timeout.
  When a page closes a WebSocket, the browser gives it five seconds between writes
  and five seconds for the server to answer after the last byte. Once the page leaves,
  the browser allows at most five seconds in all, with at most a quarter second left
  after the closing frame goes out. This also applies when the browser keeps a page for
  Back. If the server has already sent a valid close, its code and reason stand even
  if the connection ends before the reply goes out. Otherwise a timeout is abnormal.
- The window bounds questions, pending downloads and titles separately. A common allowance for what the browser retains for a tab,
  charged where the objects are kept, remains a plan. The paper screen can measure history and outstanding loads on request.

## 5. The window

Boosty uses C++ over Pouch to link the UI half of the engine. It draws text and boxes with the engine's Skia.

- Operator vote 239 places tabs in a single row 28 px high. The alternatives were a side list taking about 200 px of a tile
  and one tile per page with Halcyon's stack taking 32 px per page. The window uses one tile. Below the tabs are Back,
  Forward, Reload or Stop, the address and a connection mark. The menu in the drawings and moving a tab to a tile of its
  own are planned. One browser process would serve those tiles.
- `Ink` selects IBM Plex Sans with a generic sans-serif fallback. `Colors` starts with built-in colours, reads roles from
  `HALCYON_PALETTE` and blends colours for the field, quiet text, disabled controls and selection.
- While editing, the address line holds the user's text. Otherwise it shows the committed address, or the last address
  of an ended page, unless the user has asked for an address or history step. That destination appears wholly dimmed
  without a connection mark and can remain after a failure. The previous page receives no keys or clicks during that
  request. A reload can leave the current page interactive. After a commit, clicks wait for the new picture.
  A short page with a visible field can take input while an image is still loading. Once parsing ends, the engine
  checks whether the page is ready to show, including any stylesheets and fonts it still needs.
- For a loaded website the registered part of its name is in full ink and the rest dimmed. The engine's rule selects
  Punycode where letters could be mistaken for others. For `about:blank` the engine can supply the maker's site.
  The line keeps `http://` before an HTTP maker's name.
  A local maker reads `a local page`. If the maker is unknown, the line says `another page` unless the user's own blank address
  arrived without a main frame opener at any time from the start of the load through commit.
  Reload, Back and Forward keep that exception only for the same history entry and only if the return load also had no opener.
- A lost address or history request has bounded retries. Repeated losses or a page that stops responding while blocking the request
  can cause Boosty to end that page's process. A cancelled reload is dropped. An unresponsive page with no request to leave can stay
  with a notice. A page closing itself leaves the last tab open. The window preserves an edit and carries a pending
  destination into the replacement tab. A `beforeunload` question lets the user choose to stay.
- Each history step counts from the pending step. Back followed by Forward cancels the first step if it is still pending,
  it leads to another document and the running page is still at the selected entry (`WKPageIsStillAt`). Steps within a
  document go to the engine. If the entry disappears, Boosty still loads its address. The source is unknown,
  even for a file, on every retry and in a replacement tab.
- Before leaving for another history entry, Boosty saves eligible fields and the scroll position of each local
  frame still showing its document, even while resources are loading. If Back or Forward has to load the page
  again, it can recover what the user typed before the page ran its departure handlers. A page kept alive still
  shows any changes those handlers made. Two visits to the same address keep separate fields, including when
  the user reloads or enters the address again before an image arrives.
  Passwords and fields with autocomplete disabled stay out of the saved form data.
- Search text goes only to an engine the user has named with `search https://example.org/?q=%s` in `~/lib/boosty`
  (operator vote 242). Without an engine the window displays instructions and sends nothing.
- Notices cross the upper border of the page, which the page cannot draw across. Either the browser or a page can put
  words wholly inside the page area. The browser draws load errors and reports of an ended process there. A form
  resubmission asks for confirmation. A certificate failure can take the page's place.
- The window draws `<select>` lists, context menus, the finder and question boxes (`alert`, `confirm`, `prompt`, login,
  leaving a page, forms and files). A question belongs to its tab. It sits below the address field or below an existing
  notice. Each tab can hold eight download questions and four others, one visible at a time.
  Answers wait for half a second of visibility.
  Returning to an empty tab with a question gives the keys to the question. Ctrl+L still starts an address edit.
  The pause starts again on leaving the address line unless the user clicked inside the box. A key or click counts
  at the time the display reader received it. A clipboard wait cannot turn an earlier press into an answer.
  The heading, warnings and buttons take space before the page's words. Buttons wrap onto another row.
  A box returning to the front waits for paint before the pause begins. A change in its position or size
  requires another paint and a fresh click pause.
  Page-initiated form resubmissions and logins count toward the option to silence questions. While a
  user navigation is pending the old page's silence cannot suppress a login for the new page. A file question
  gets a notice when the queue is full. If the destination process dies during a leave question, the browser
  selects a replacement using the same decision.
  A browser menu waits half a second and a page list waits 300 ms. An early press restarts the pause.
  Choosing with the opening press requires movement of more than four points along at least one axis.
  A click beside a list can still operate the browser's controls. Over the page it only closes the list.
- Only one browser can hold the persistent store. A second ordinary launch reports the conflict on the terminal and keeps
  website data for the session only. An explicitly private launch skips the lock.

The window handles its shortcuts before the page. Ctrl+L edits the address and F6 toggles editing. Ctrl+T opens a tab
and Ctrl+W closes it. Ctrl+Tab goes forward and Ctrl+Shift+Tab goes back through the tabs. Ctrl+PageDown and Ctrl+PageUp
keep their respective directions with Shift. Ctrl+1 through Ctrl+8 select by number and Ctrl+9 selects the last tab.
Ctrl+R or F5 reloads, Alt+Left and Alt+Right step through history, and Ctrl with plus, minus or 0 changes or resets the size.
Ctrl+F opens the finder. Ctrl+G and F3 repeat a search and Shift reverses it. Escape can end a drag, dismiss a menu,
answer a question or close the finder. In the address field Escape dismisses the notice and ends editing. The window
takes Escape to stop a load when `Tab::canStop` holds. Otherwise the page can receive it.

## 6. Clipboard, downloads, text

- The clipboard serves one browser window. A paste supplies the text for the user's action. A page process can copy for
  five seconds after a user action. The editor and scripts apply the same origin check to pasted and
  dropped HTML. An empty or oversized paste leaves selected text in browser fields intact.
  A paste too large for the space after replacing the selection gives the same notice as an oversized line.
  For a different or unknown origin only approved HTML elements and attributes survive. Forms, dialogs
  and summaries keep their text in plain blocks so adjoining words stay separate. Labels and buttons
  keep their words without the controls. Embedded pages and media are removed.
  Web, mail and phone links, pictures, text formatting and table borders and padding can stay.
  Font sizes use absolute keywords or lengths up to 72 CSS pixels. Vertical alignment and list markers
  take keywords. The editor keeps its space marks and one paragraph mark at each marked end.
  The bounds on vertical formatting leave horizontal overflow to the editor, even for an unbroken line.
  Nested headings lose their heading
  style. Pasted content loses fixed positioning and decoration thickness. The window accepts up to 1 MiB of cleaned text. Halcyon clipboard integration remains planned.
- The browser asks before saving a download. The network process writes in a shared directory and the browser moves
  the finished file to a free name in `$HOME/downloads`. Four files can wait for the current page and
  four for earlier pages of the tab, with 64 in all. Curl normally ends a transfer after a minute below
  one byte per second. A server wait spares a tab from sleep for 30 seconds if it began in front
  or within 30 seconds of leaving the front. Saving a worker response keeps the tab awake while
  its bytes arrive. A crash or sleep leaves pending files in place. When a page leaves for another,
  the website with the most waits gives up its oldest unanswered request first. Ties go to the
  group with the oldest wait. Without a website each visit counts separately. A late start counts
  against the earlier limit and displaces nothing. Existing questions keep their places up to eight.
  A background tab retains the last file notice, even after a visit too short to show it for half
  a second. If a page closes itself the notice follows the requests or goes to the returning tab.
  Files from earlier pages have their own question count. “No more of these” follows the waiting
  files of that website or visit, even after a change of tab. A `data:` address has no site,
  even when shortened.
  A download cross takes a press after half a second continuously visible without a box, finder,
  notice or list over it.
  Closing a tab by hand ends its pending requests. If a page closes itself, its questions and waits move to
  the opening tab. When that tab is gone, asleep, closing or full, the original tab keeps them without its page.
- The chooser copies a positive reported length exactly, even if a log grows during the copy. A file
  served with a reported size of zero is read until it ends.
- When a load becomes a download, the network process supplies the save question's address and answer.
  A service worker's answer uses the address requested of the worker. Encoded files, transfers with
  Transfer-Encoding and worker answers show no promised length. All four writers finish their writes
  and check close before handing the file over. A worker download uses a navigation preload only if
  the response came from it. The browser waits for the save decision before reading a
  worker's response stream. Once the user agrees, the browser can send up to eight
  pieces of at most 1 MiB each before waiting for the writer. A page receiving a
  worker response has the same limit. The first chunk goes out immediately.
  While waiting for a receipt, the browser can combine small chunks into one
  piece. The worker can still hold data of its own.
  A site can still replace or unregister its worker while a file is being saved.
  If the worker has sent the whole file, the writer can finish even after the
  worker stops. A complete answer still awaiting approval can also survive the
  update if it fits within the eight pieces.
  A waiting update can also take over automatically when the last page using that
  worker closes or navigates away. If the transfer breaks off, the browser reports
  the interruption and discards the partial file.
  A local failure stops the transfer and any final messages after cancellation are discarded. The engine remembers
  the page at the download decision. Up to eight approvals per page process can await a start.
  Approval can precede the page's network connection. The network retires unused approvals on
  disconnect, or on process exit when no connection remains. A file that has already
  started continues even while the browser is waiting for its first message.
  A missing TLS shutdown can finish an HTTPS response only when
  curl reports that specific reason and neither a length nor transfer coding frames the body.
  Disk sync runs on the browser's file queue.
- Boosty reports a file as saved after checking its length, flushing and closing it. When a copy is needed,
  the browser writes a hidden file and gives it a free final name once complete. It holds a lock where
  the server supports one. The sweep always requires a lock, so it leaves files on lockless servers alone.
  After two seconds shutdown allows a separate cleanup thread another half second. The first copy
  of the next run follows the downloads directory and checks its entries without following links for
  unlocked, regular temporary files owned by the user that match Boosty's numeric naming pattern.
  A temporary lock failure may have left another browser writing without a lock. The sweep skips
  anything modified in the last ten minutes.
  Files given to a page also wait for the copy to finish.
- If a link opens a tab just for a file, the original tab gets the question if it is still awake. The empty tab closes
  only while the original tab is still there. Boosty checks again before closing it. A page that has arrived, an address
  being edited, a navigation command in that tab or input to its page keeps it open. If the empty tab is in front
  when it closes, Boosty returns to the tab with the question. Closing it in the background leaves the current tab in front.
- The file chooser copies a selected file into the shared directory. The page receives the copy's name. Saved form state
  can restore only files chosen in that process. The engine passes the form's file permissions to the process receiving the load.
  A redirect to a different address takes only its own body. When it sends no form, "Send again" is not repeated.
  If saved file permission has been lost, the current tab tells its user why it skipped the submission.
- Dragging stays inside the page. The window handles the pointer and the picture of the drag. Page data stays in the page process.

## 7. Proof

These are verification targets. The resource tests in item 3 depend on B-6d.

1. `/bin/mycelium-probe` stands in for each child through `pagepaint --program`. It checks one root per launch. The page must have
   `0d 1| 2| 3 4`, list the fonts and read their contents. Compare with the shell's view, including a known face, a font only on the system
   disk and a same-name override in the pool. Check that the page cannot reach `/net`, the user's files, the terminal or other services,
   start a child, attach a file server, write to the console or obtain executable memory before the grant.
2. Start a network load to exercise the other role. With and without a store, expect `0d 1| 2| 3`. Check the certificate bundle byte for
   byte against the shell, `/net`, a temporary file, isolation of the store, a network restart and the same confinement rules.
   The Linux tests use a user namespace and build the roots in the children (`LinuxStandIns.cpp`). The native spawn and the joined
   directories require the device checks.
3. Under the page budgets, a page that exhausts memory or sends a thousand dialogs should end alone.
   With the process allowance full and no cached process to release, the next process should put the oldest eligible background tab to sleep.
4. TLS from the network in a tile, a wrong certificate refused with words, over the test server and one public site.
5. The picture against the headless one: the page's rectangle in the tile is `WKPagePaint`'s, pixel for pixel.

## 8. Order of work

The table gives the planned sequence. The window already supports multiple tabs and `docs/manual/25-boosty.md` is present.
B-6d and B-6e are present for verification except for integration with the desktop clipboard and the remaining plans above.

| Step | What | Needs |
|---|---|---|
| B-6a | the page's opens measured; fonts at the page root; `file:` only where the browser said | device |
| B-6b | window over thyla_tap with tabs, paint, pointer, keys and address line | corona's landing |
| B-6c | roots of the two children, the grant by name, the probe role | kernel + corvus, audit |
| B-6d | sleeping tabs, process and memory budgets, memory pressure | accounts on main |
| B-6e | dialogs, menus, find, downloads, clipboard, drag and drop | corona's clipboard |
| B-6f | audit over all and final manual review | |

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

These figures cover the first complete picture. Later use while scrolling was not measured. The run for theguardian.com
ended after 0.2 s at 7 MB, possibly at a refusal or a consent page, and is excluded. These measurements informed the
512 MiB ceiling (about four times the heaviest page), the quarter-share rule and the 24-process target in section 4.
A session measurement remains due.
