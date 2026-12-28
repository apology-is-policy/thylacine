# Boosty

Boosty is Thylacine's web browser. It shows websites and local HTML files in
a Halcyon tile of its own, with a line of tabs, an address line and the page
below them. The pages are laid out and run by the WebKit engine, which is part
of the program.

A window is either an ordinary one, which keeps cookies and what websites
store for the next time, or a private one, which keeps none of it. Both need a
Halcyon session, because Boosty has no text mode, and an image that was built
with the browser. Websites also need a working network connection; local files
do not.

Every page runs in a process that can open none of your files and has no
network connection of its own. What a page may read is fetched for it by other
parts of the browser, which check each request first.

## In Practice

### Open a page

In a Halcyon shell, give Boosty one or more addresses:

```sh
/webkit/boosty example.org
```

The window opens with one tab for each address. Without an operand it opens an
empty tab with the caret in the address line. The shell waits until the window
is closed; to keep using it, append ` &` to the command.

To go to another address from the window, press Ctrl+L, type the address and
press Enter. While the new page is on its way, the address line shows its
address dimmed and the old page stays visible, but keys and clicks no longer
reach the old page. Escape stops the load and gives the old page back.

### Enter an address

An address can be typed without `https://`. Boosty adds it, and it uses
`http://` instead for this machine and for the numbers of a private network,
such as `192.168.0.10`. To reach any other site without encryption, type
`http://` in front of its name.

| Typed | Opened |
|---|---|
| `example.org/news` | `https://example.org/news` |
| `localhost:8080` | `http://localhost:8080` |
| `192.168.0.10` | `http://192.168.0.10` |
| `http://example.org` | `http://example.org` |
| `/path/to/page.html` | the local file with that path |
| `~/path/to/page.html` | the file below your home directory |

A single word counts as an address when it contains a dot or a colon, is
`localhost`, or is followed by a slash. A machine named `printer` on your
network is therefore reached as `printer/`.

### Search from the address line

Words that are no address are sent to a search engine only after you have
named one, and Boosty comes without any. Until then nothing is sent, and a
sentence below the address line says how to name one: add a line to the file `lib/boosty` in your home directory:

```text
search https://example.org/?q=%s
```

Replace the address with the one that your search engine documents. It must
begin with `https://`, unless the engine runs on this machine or in your
private network, and it must contain `%s` exactly once, after the name of the
site. Boosty puts the words in the place of `%s`. The file is read at each
search, so a change applies without a restart.

### Read local pages

Give the path of an HTML file as the address. The page can use images, scripts
and other files that lie in its own directory or below it, and no others. A
link from it to a local file elsewhere does nothing; open that file by its
path. Regular files of up to 256 MiB can be read.

What a local page stores, for example with `localStorage` or in a database,
lasts while the page stays in its tab. A reload keeps it. It is gone once the
tab is closed, and a second tab that shows the same file starts empty.

### Use several tabs

Ctrl+T opens an empty tab, and Ctrl+W closes the current one. A link opens in
a tab of its own, behind the current one, when it is clicked with the middle
button or with Ctrl held down. Closing the last tab closes the window.

The window holds 100 tabs. Pages can open 80 of them; the other places are left
to you. When the line of tabs is full, use the signs at its ends or the mouse
wheel to move it.

A page can open another page only in answer to a click or a key, one for each.
When it tries more, a notice says that it wanted to.

The link to a page that you have visited has another colour. Each tab remembers
its own visits until it is closed.

A tab that you have not looked at for a long time may be put to sleep. It stays
in the line, and its page is loaded again when you go to it; "Sleeping tabs"
below describes when this happens.

### Answer a page's question

A page can show a message, ask for a decision or a line of text, or ask you
to stay when you leave it. Such a question appears in a box that hangs from the
address line, and its first line names the site that asks. When the question
comes from another site's part of the page, the line names both sites. Press
Enter to accept or Escape to refuse, or click one of the buttons. An answer is
accepted only after the box has been visible for half a second, and a key or a
click that comes too early starts this time again.

The page waits until you have answered, while the other tabs and the keys of
the window continue to work. A tab in the background that has a question is
marked in the line of tabs. From its second question on, a page can be
silenced with Ctrl+Enter, `No more of these`. This also refuses the page's
questions that are waiting, and lasts until the tab shows another page.

A site that requires a name and a password asks in the same kind of box. Boosty
remembers both until the window is closed and writes them nowhere. When the
connection is not encrypted, the box says that others may read them.

### Save a file

When a link leads to a file that Boosty does not display, or when a site
offers one, a box asks whether to save it and under which name. The file is
written to `~/downloads`. If that name is taken, Boosty adds a number and
leaves the existing file as it is.

Lines at the bottom of the window show the progress of each file, and the sign
at the end of a line cancels the transfer or removes the line. Closing the
window cancels what is still on its way; the first attempt to close it says so
and leaves the window open.

Up to four files of a tab can wait for your answer or for their server. Boosty
refuses further ones and says so. Closing the tab ends those that are waiting.

### Give a file to a page

When a page asks for a file, a box asks for its path. Relative paths begin at
your home directory. The names that match what you have typed are listed below
the line: choose one with the arrow keys, complete it with Tab, or click it.
Names that begin with a dot are listed only after you have typed the dot. When
a page accepts several files, enter them one after another and finish by
pressing Enter alone.

The page receives a copy of the file and its name. It does not learn the
directory the file is in. If the page's process ends and you load the page
again, choose the file once more. If you have sent the file already and load
the answer again, Boosty asks first and then sends the same file again.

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
with the actions for a link when the pointer is on one.

Selected text, links and the things that a page offers for it can be dragged to
another place in the same page. The sign beside the pointer shows whether that
place accepts them, and Escape ends the drag.

In this version the clipboard connects the pages and lines of one Boosty
window. It does not reach other programs. Text of up to 1 MiB can be copied.

### Browse without keeping anything

```sh
/webkit/boosty --private example.org
```

A private window forgets cookies and everything that websites store when it is
closed. The websites themselves, and the network between, see the
same connections as from an ordinary window.

Only one Boosty of a user can keep data at a time. A second one that is
started beside it behaves like a private window, and it writes a line to its
terminal that ends with `another browser holds it`.

### Recover from a page that fails

When a page cannot be shown, its place holds a heading and a sentence that
gives the reason, such as `No computer with this name was found.` Ctrl+R tries
again.

A page's process can end, for example because the page needed too much memory.
The other tabs continue, and the tab says `This page has ended`; Ctrl+R loads
the page again. Text that was typed into a form of that page may be lost.

A page that is busy may stop answering. A notice says so, and Ctrl+R ends its
process and loads the page anew. You do not have to wait for such a page to
leave it: typing another address, going back or closing the tab works at any
time.

A page whose certificate cannot be verified is not opened, and Boosty has no
way to open it in spite of that. Check the clock of the machine first, since a
wrong date makes valid certificates fail.

### Keys

These keys belong to the window, and no page receives them.

| Key | Action |
|---|---|
| Ctrl+L, F6 | Edit the address; F6 also returns to the page. |
| Ctrl+T | Open an empty tab. |
| Ctrl+W | Close the tab. |
| Ctrl+Tab, Ctrl+Page Down | Go to the next tab. |
| Ctrl+Shift+Tab, Ctrl+Page Up | Go to the previous tab. |
| Ctrl+1 to Ctrl+8 | Go to the tab with that number. |
| Ctrl+9 | Go to the last tab. |
| Alt+Left, Alt+Right | Go back or forward, one page for each press. |
| Ctrl+R, F5 | Load the page again. |
| Ctrl+F | Find words in the page. |
| Ctrl+G, F3 | Go to the next place found; with Shift, to the previous one. |
| Ctrl+Plus, Ctrl+Minus, Ctrl+0 | Enlarge, reduce, or reset the page's size. |
| Escape | Stop what is loading. |

### Command reference

- `boosty [--private] [ADDRESS...]`: open a window with a tab for each address.
- `--private`: keep nothing that websites store.
- `--`: end the options.

| Exit status | Meaning |
|---|---|
| 0 | The window was opened and has been closed. |
| 1 | No window could be opened, for example outside a Halcyon session. |
| 2 | An option is invalid. |

### What is not supported

This version does not print, does not exchange text with other programs, and
cannot drag from one page or program to another. A page cannot be given a
whole directory. A file that is offered for saving by a site that asks for a
name and password at that moment is refused.

## Technical Details

### The processes

Boosty runs as three kinds of process. The browser process owns the window,
the address line and the history, and it alone reads local files. One network
process makes all connections and holds cookies and stored data. Each page has
a process of its own, and a tab gets a new one when it goes to another site.

The page and network processes are started without the namespace of your
session. A page's process can name nothing except a directory of fonts; the
network process can name `/net`, the certificates, a directory for temporary
files and the browser's store. Because neither namespace holds any other path
into your home directory, these processes cannot open a file there. Neither kind can start other programs, use your terminal or
continue after the browser has ended.

A page therefore reaches a file or a website only by a message to one of the
other two processes. The browser process answers for a local file when the
file lies in or below the directory of a page that you opened, and the network
process refuses addresses of local files altogether.

### Sleeping tabs

Each page takes a process and memory, so Boosty limits both. A page's process
may use 512 MiB, or a quarter of the memory that your programs may use
together if that is less. A page that needs more is ended, and its tab says so.

Boosty keeps at most 24 page processes when it can put a tab to sleep. The tab
that you have not looked at for the longest time is chosen first. Its process
ends, and the tab keeps its name and address. When you return to it, the page is
loaded again and scrolled to where it was. What only a script of the page held
in memory is lost.

Tabs are also put to sleep, one each second, while less than an eighth is
left of the memory that you or the whole machine may use.

Some tabs are never put to sleep: the current one, one that plays sound or has
an open question, a page in which you have typed or dropped something or to
which you have given a file, a page that was the answer to a form, and two pages
of which one opened the other and that share a process. A page that is still
loading is left alone for half a minute. When no tab can sleep, Boosty allows
six more processes and then refuses to open another tab.

Workers of a website normally run in the process of one of its pages. Those that
cannot do so share four further processes, each with a quarter of the memory of
a page. A worker that finds no free process waits for one.

### What a page learns from the clipboard

A page can read the clipboard only when you paste into it, and it receives
nothing but the text of that paste. It can write to the clipboard only within
five seconds after a key or click of yours in that page. Control characters are
removed from copied text, because they could otherwise make a terminal run a
command that was not visible in the page.

### Compiled scripts

Scripts run faster when their code is compiled, which requires the clearance
`jit`. The browser asks `corvus` for it on behalf of each page's process, by
naming that process; the browser itself runs without the clearance. When `corvus` does
not grant it, the page works and its scripts are interpreted.

### What is kept

An ordinary window stores data below `lib/webkit` in your home directory.
The browser holds a lock in that directory for as long as it runs, and a
browser that finds the lock held stores nothing there. Such a browser, and a
private one, puts temporary files into a directory of its own under `/tmp` and
removes it at the end.

Only what websites store goes there. What a local page stores is held in
memory for the process that runs the page, and it is dropped when that process
ends.

A website can appear in a frame inside another website's page. What it puts
into local storage or a database there is kept apart from what it stores in a
tab of its own.

### The address line

The address shown is the one of the page below it, or, dimmed, the one that you
have asked for and that has not arrived. Because keys and clicks reach a page
only while the line names it, what you type cannot go to a page that is about
to be replaced.

The registered part of a site's name, such as `example.org` in
`www.example.org`, is drawn in full ink and the rest of the address is dimmed.
A name that contains letters easily taken for others is shown in its encoded
form, which begins with `xn--`. A user name in front of an `@` is left out. A
page without an address of its own is shown as `about:blank` with the name of
the site that made it.

Notices from the browser hang from the address line and cross the border above
the page. A page can draw only below that border, so a message that lies wholly
inside the page was written by the page.
