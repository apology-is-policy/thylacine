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
separate tab, up to 24 tabs. Without an address, Boosty opens an empty tab.
You can start typing as soon as you see `Address` in the field. The shell
waits until you close the window. To keep using the shell, append ` &` to
the command.

To go to another address, press Ctrl+L, type the address and press Enter.
To return to the previous page, press Alt+Left. Alt+Right takes you forward
again.

When you enter an address or step back or forward, Boosty dims the whole
destination address while it waits for the page. You may still see the
previous page, but it no longer receives keys or clicks. Press Escape to stop
the request. If you are editing the address, the first Escape ends the edit.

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

Ctrl+T opens an empty tab. Ctrl+W closes the current tab. When you close
the last tab, the window closes. If the last page closes itself, the tab
stays open. An address you are editing or have just asked for survives
the page closing itself.

To open a link behind the current tab, click it with the middle button or
hold Ctrl while you click. This works for ordinary web and file links that
use a GET request without a body. A frame within a page must also have
permission to open a new tab.

A click or key press sent to a page allows it to open one tab. Once 20 tabs
are open, including those you opened yourself, pages and background links
cannot open another. You can still use Ctrl+T up to the window limit of 24.
At that limit, close a tab first. A refused request can produce a notice in
the current tab. A background link can also leave the window unchanged
without a notice.

Each tab remembers which website links you have visited until you close
the tab. A page can show visited links in a different colour. Marks for
visits between local pages last only as long as their local data and are
unavailable to websites.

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
| Ctrl+Plus, Ctrl+Minus, Ctrl+0 | Enlarge, reduce or reset the page's size. |
| Escape | While editing, dismiss the notice and end the edit. Otherwise stop a request if possible. The page can receive Escape when there is nothing to stop. |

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

This version has no menu, downloads, printing or dialogs. It cannot answer
a site's request for a user name and password in a browser dialog. If
reloading a page would send a form again, Boosty displays a notice. Return
to the form to submit it again.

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

### Compiled scripts

Compiling scripts requires the clearance `jit`. When `corvus` does not
grant it, Boosty runs the scripts through an interpreter.
