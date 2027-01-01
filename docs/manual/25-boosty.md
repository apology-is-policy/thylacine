# Boosty

Boosty is Thylacine's web browser. It shows websites and local HTML files in
a Halcyon tile of its own, with a line of tabs, an address line and the page
below them.

Use an ordinary window to keep cookies and other website data between visits.
Use a private window to start with an empty store and discard its contents
when you close the window.

Both need a Halcyon session and a system image that includes Boosty. You can
read local files without a network connection. To visit a website you also
need a connection to its network.

## In Practice

### Open a page

In a Halcyon shell, give Boosty the address of the page you want to open.

```sh
boosty example.org
```

You can give several addresses on the same command line. Each opens in a
separate tab, up to 100 tabs if there is room for their pages. Without an
address, Boosty opens an empty tab.
You can start typing as soon as you see `Address` in the field. The shell
waits until you close the window. To keep using the shell, append ` &` to
the command.

To go to another address, press Ctrl+L, type the address and press Enter.
To return to the previous page, press Alt+Left. Alt+Right takes you forward
again.

When you enter an address or step back or forward, Boosty dims the whole
destination address while it waits for the page. You may still see the
previous page, but it no longer receives keys or clicks. Press Escape to stop
the request when the page has the keys. In the address field, Escape ends
the edit first.

### Enter an address

Boosty adds `https://` to a web address unless you specify a scheme. For
`localhost`, loopback addresses and numeric addresses on private or
link-local networks, it adds `http://`. To reach any other site without
encryption, type `http://` in front of its name.

| Typed | Opened |
|---|---|
| `example.org/news` | `https://example.org/news` |
| `localhost:8080` | `http://localhost:8080` |
| `192.168.0.10` | `http://192.168.0.10` |
| `http://example.org` | `http://example.org` |
| `/path/to/page.html` | the local file with that path |
| `~/path/to/page.html` | the file below your home directory |

For a single word without a scheme, Boosty examines the part before the first
`/`, `?` or `#`. It tries this as a host name if it contains a dot or a
colon, is `localhost` or is followed by a slash. To reach a machine named
`printer`, type `printer/`. A decimal such as `3.14` counts as search text.
If Boosty recognises a scheme it cannot open, it displays a notice.

### Search from the address line

Boosty has no default search engine. Until you choose one, entering
search text in the address line displays instructions and sends nothing.

To choose an engine, put a line of this form in `lib/boosty` in your home
directory. Replace the example address with the one your search engine
documents.

```text
search https://example.org/?q=%s
```

Use `https://`, or `http://` for a local address as described above. Put
`%s` exactly once after the name of the site. Boosty replaces it with your
search text. It reads the file at each search, so changes take effect without
a restart.

### Read local pages

Enter the path of an HTML file in the address line. The page can read images,
scripts and other files in the directory you opened it from and in that
directory's subdirectories. To read a page outside that directory, enter
its path yourself.

A page directly under `/` can read only its own file. Boosty excludes its
profile directory, `lib/webkit` under your home directory, from local page
reads. The size limit for a regular file is 256 MiB, or 16 MiB for a
synchronous read.

Treat data saved by a local page as temporary. Reloading the page can
preserve it, but it can disappear even while the tab stays open. Opening
the same file independently in another tab gives it a separate store.

### Use several tabs

Ctrl+T opens an empty tab. Ctrl+W closes the current tab. A page can ask
whether you want to leave. Closing the last tab closes the window. If the last
page closes itself, the tab stays open. Boosty keeps any address you
are editing or have just requested.

To open a link behind the current tab, click it with the middle button or
hold Ctrl while you click. This works for ordinary web and file links that
use a GET request without a body. A frame within a page must also have
permission to open a new tab.

A click or key press sent to a page allows it to open one tab. Once 80 tabs
are open, including those you opened yourself, pages and background links
cannot open another. You can use Ctrl+T up to the window limit of 100 if
there is room for another page. If Boosty refuses a new tab, close one first.
A refused request can produce a notice in the current tab. A background link
can also leave the window unchanged without a notice.

Each tab remembers which website links you have visited until you close
the tab. A page can show visited links in a different colour. Marks for
visits between local pages last only as long as their local data and are
unavailable to websites.

When the line of tabs is full, use the arrows at its ends or the mouse wheel
to move along it. A background tab may go to sleep to free memory. Its tab
remains in the line. Select it to load the page again.

### Answer a page's question

A page can show a message, ask for a decision or a line of text, or ask you
to stay when you leave it. Boosty displays the question in a box below the
address field. The heading describes the page and can also name a frame
within it. Press Enter to accept or Escape to refuse, or click a button.
Boosty accepts an answer after the box has been visible for half a second.
An earlier key press or click restarts this interval.

The page waits until you have answered, while the other tabs and the keys of
the window continue to work. A tab in the background that has a question is
marked in the line of tabs. From its second question on, a page can be
silenced with Ctrl+Enter, `No more of these`. This also refuses the page's
questions that are waiting, and lasts until the tab shows another page.

A site that requires a name and a password asks in the same kind of box. Boosty
remembers both until the window is closed and writes them nowhere. When the
connection is not encrypted, the box says that others may read them.

If reloading a page would send a form again, Boosty asks first. Choosing
`Send again` can repeat the original action.

### Save a file

When a link leads to a file that Boosty does not display, or when a site
offers one, a box asks whether to save it and under which name. The file is
written to `~/downloads`. If that name is taken, Boosty adds a number and
leaves the existing file as it is.

Lines at the bottom of the window show the progress of each file, and the sign
at the end of a line cancels the transfer or removes the line. Closing the
window cancels unfinished downloads. The first attempt to close it displays
a warning and leaves the window open.

Up to four files from the current page and four from earlier pages of the
same tab can wait for their server or for your answer. Questions already
asked keep their places when you change pages. A minute of silence from
the server normally ends the transfer. If the tab sleeps, pending files
keep their places. When you save a file that a website's worker is still
making, Boosty keeps the tab awake until the transfer ends.

From the second question about files from earlier pages, Ctrl+Enter refuses
the files already waiting from that website in this tab. For pages without
a website it applies to that visit alone. The choice follows those files
if they move to another tab. The current page can still ask its own questions.
Closing the tab ends its pending requests. If
the page closes itself, the requests pass to the tab that opened it. When
that tab cannot take them, they stay in the original tab without the page.
A download notice still on screen when the page closes itself stays available
in the tab that takes its place or receives its requests. If you pass through
a tab in less than half a second, its download notice waits for your return.

### Give a file to a page

When a page asks for a file, a box asks for its path. Relative paths begin at
your home directory. The names that match what you have typed are listed below
the line. Choose one with the arrow keys, complete it with Tab or click it.
Names that begin with a dot are listed only after you have typed the dot. When
a page accepts several files, enter them one after another and finish by
pressing Enter alone.

The page receives a copy of the file and its name. It does not learn the
directory the file is in. If the page's process ends and you load the page
again, choose the file once more. If you reload a form response, the same file
can be sent again with the form.

### Find words in a page

Press Ctrl+F and type. The page scrolls to the first place where the words
stand, all places are marked, and the finder shows which of them is selected,
such as `3 of 12`. Enter or F3 goes to the next place, and Shift with either
key to the previous one. Escape closes the finder. Capital and small letters
are treated alike.

### Copy and paste

Select text in a page and press Ctrl+C to copy it, and Ctrl+V to paste it into
a form, the address line or the finder. Ctrl+Shift+V pastes plain text without
its formatting. The right mouse button opens a menu with the same actions, and
with the actions for a link when the pointer is on one. When you paste from
another website, Boosty keeps text, links, pictures and basic formatting
but leaves out controls, embedded pages and media players.

Selected text, links and the things that a page offers for it can be dragged to
another place in the same page. The sign beside the pointer shows whether that
place accepts them, and Escape ends the drag.

In this version the clipboard connects the pages and lines of one Boosty
window. It does not reach other programs. Text of up to 1 MiB can be copied.

### Browse privately

```sh
boosty --private example.org
```

A private window forgets cookies and other website data when it closes.
Websites and the network between you and them see the same connections as
from an ordinary window.

Only one Boosty window per user can keep website data between sessions. If
you start another ordinary window while the first holds the store, the new
window behaves like a private one. A line on its terminal ends with
`another browser holds it`.

### Recover from a page that fails

If a page you requested fails to load, Boosty can replace it with the heading
`This page did not load` and a reason, such as `No computer with this name was found.`
Press Ctrl+R to try again. Other failures can leave the page in place and
show a notice below the address line.

If a page stops answering, you can wait, enter another address, go back or
close the tab. Ctrl+R ends the unresponsive page and tries to load it again.
You may lose text you entered in a form.

If you see `This page has ended`, use Ctrl+R when the message offers it.
A page opened without an address may have no history to reload. In that case
open it again from the page that created it. If a page ends while you are
waiting for another, Boosty may retry the request or report that the new
page did not load.

Boosty refuses a page whose certificate it cannot verify. Check the machine's
clock first, since an incorrect date can make a valid certificate fail.

### Keys

| Key | Action |
|---|---|
| Ctrl+L | Edit the address. |
| F6 | Switch between the address field and the page. |
| Ctrl+T | Open an empty tab. |
| Ctrl+W | Close the tab. |
| Ctrl+Tab, Ctrl+Page Down | Go to the next tab. |
| Ctrl+Shift+Tab, Ctrl+Page Up | Go to the previous tab. |
| Ctrl+1 to Ctrl+8 | Go to the tab with that number. |
| Ctrl+9 | Go to the last tab. |
| Alt+Left, Alt+Right | Go back or forward one step. |
| Ctrl+R, F5 | Reload the page or retry a request. |
| Ctrl+F | Find words in the page. |
| Ctrl+G, F3 | Go to the next match. Hold Shift to go to the previous one. |
| Ctrl+Plus, Ctrl+Minus, Ctrl+0 | Enlarge, reduce or reset the page's size. |
| Escape | End a drag, dismiss a menu, refuse a question, close the finder or end an edit as applicable. Otherwise stop a request if possible. The page can receive Escape when there is nothing to stop. |

### Command reference

```text
boosty [--private] [--] [ADDRESS...]
```

The `--private` option opens a private window. Use `--` to end the options
before an operand that begins with a hyphen. Boosty interprets each operand
as it would text entered in the address line.

| Exit status | Meaning |
|---|---|
| 0 | The window was opened and has been closed. |
| 1 | No window could be opened, for example outside a Halcyon session. |
| 2 | An option is invalid. |

### Limitations

This version does not print, does not exchange text with other programs, and
cannot drag from one page or program to another. A page cannot be given a
whole directory. A file that is offered for saving by a site that asks for a
name and password at that moment is refused.

## Technical Details

### Reading the address line

A notice that crosses the border between Boosty's address line and the page
comes from Boosty. A page can draw only below that border. Text wholly
inside the page area can come from either source. Boosty itself puts load
errors and messages about a page ending there.

While you edit the address, the field shows your text. A wholly dimmed
destination is the address you requested. It can remain there after the
request fails. Otherwise the line gives the current page's address or, if
the page has ended, its last address. After the address changes, the previous
picture may remain briefly. Clicks wait for the new picture. When you reload
the current page, it can still receive keys and clicks during the reload.

For a loaded website Boosty draws the registered part of its name, such as
`example.org` in `www.example.org`, in full ink and dims the rest. It omits
a user name before an `@`. Some international names appear in an encoded
form beginning with `xn--` when their letters could be mistaken for others.

A page without an address of its own appears as `about:blank`. Boosty names
the site that made it when known. It can also say `a local page` or
`another page`, or give no attribution.

### Page lifetime

A page normally runs in a separate process. When one page opens another,
they can share a process while they retain access to each other's windows.
If that process ends, both pages can end together. Tabs running in other
processes can continue.

A local page's storage and databases are held in memory for the lifetime
of its process. A reload that reuses the process can keep them. A change of
process loses them even if the tab stays open.

### Website data

An ordinary window keeps website data under `lib/webkit` in your home
directory when the store is available and Boosty can lock it. A private
window skips the lock.

A website can appear in a frame inside another website's page. What it puts
into local storage or a database there is kept apart from what it stores in a
tab of its own.

### Sleeping tabs

A page process can use up to 512 MiB or a quarter of the memory available
to your programs together, whichever is less. A page that exceeds its
allowance can end. Boosty reports this in the tab.

When the number of page processes exceeds 24, Boosty releases cached pages
first, then puts eligible background tabs to sleep, starting with the one
you viewed least recently. Returning to a sleeping tab reloads its page and
restores the scroll position. State held only by its scripts is lost.

When less than an eighth of the memory available to your programs or the
machine remains, Boosty can put a tab to sleep each second even below that
limit.

Boosty keeps the current tab awake. It also keeps a tab awake while it plays
sound, has an open question, awaits a page you requested or shares a process
with another tab. Pages you have typed into, dropped something into or given
a file to stay awake, as do pages that would need a form sent again. An
otherwise eligible page that is still loading gets half a minute after it
arrived or was last seen. At 30 page processes, if no tab can sleep, Boosty
refuses to open another tab.

Workers that cannot run alongside a page of their site share up to four
additional processes. Each gets a quarter of a page's allowance.

### What a page learns from the clipboard

A page receives clipboard text when you paste into it. If you copied from
a page in this window, formatting can accompany the text. A page can copy
within five seconds of a key press, click or command you gave it. Boosty
removes control characters other than tabs and line breaks from copied text.

### Compiled scripts

Compiling scripts requires the clearance `jit`. When `corvus` does not
grant it, Boosty runs the scripts through an interpreter.
