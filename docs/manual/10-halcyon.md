# Halcyon

Halcyon is Thylacine's graphical environment. When a user logs in on a system
configured for it, a Halcyon session fills the display with tiles. Most tiles
are terminals running the user's shell; a graphical program such as `gallery`
shows its surface in a tile of its own. In a terminal tile, the shell's
prompts and the commands typed at them are set in proportional type, as is
output that a program marks up with Beacon, such as the tables of `ps` and
the file names of `ls`, which is drawn with its headings, tables and
emphasis. Other output keeps the fixed-width columns of an ordinary terminal
and is drawn as a block of its own, and a full-screen program such as the
`nora` editor is drawn as a character grid.

The session is driven mainly from the keyboard. Chords, which are key
combinations held with the Super key (the key with the Windows logo on most PC
keyboards), split the display, move the focus between tiles, zoom a tile,
switch workspaces, and open the key reference and the theme picker. A chord
acts once each time it is pressed, however long the keys are held. The mouse
focuses tiles, resizes them by their dividers, opens menus on tile headers and
on the objects a program prints, and presses the controls on the rails, the
two bars along the top and bottom of the display.

Halcyon requires a graphical display. With the default configuration,
logging in at the console starts a Halcyon session on the display; an image
built with the `ci` configuration starts the textual shell instead. The look
of a session is set by its profile: Instrument, the default, draws the two
rails, and the legacy profile draws a single status bar and offers fewer
controls. The tasks below describe the Instrument profile unless they say
otherwise.

## In Practice

### Log in and out

Log in at the console with a user name and password. The display then changes
to the session: a tile on the left runs a short tour of the environment, and
the tile on the right, which has the focus, runs your shell. The tour shows a
few objects to try and the most common chords, then starts a shell in its own
tile. The top rail shows the workspace, the focused tile's working directory
and program, the rail's controls and the time; the bottom rail shows the state
of the focused tile's last command, the most common chords and the number of
panes, in which a stack of tiles counts once.

If the file `~/lib/halcyon.rc` exists, the session runs it as a Utopia
script instead of showing the tour; here and below, `~` is the user's home
directory, which the shell also accepts as a leading `~` in a command. The
script can arrange tiles and start programs in them with the `halcyon`
command; an empty file starts the session with the shell tile alone.

To log out, close every tile, on every workspace. Super+Shift+Q closes the
focused tile, and when the last tile closes, the session ends and the console
shows the login prompt again. The command running in a tile is ended when the tile closes; a job
started in the background keeps running until you log out (see When a Tile's Program Ends).
Save your work before you close the last tile. The logout ends every program at once, an editor
that is still writing its files among them.

Typing `exit` in a shell ends the shell but keeps its tile on the screen, with
its output and a final line such as `Process ended · exit 0`. A kept tile can
be restarted in place from its header menu, which a right click on the tile's
header opens: Restart starts the tile's program again as a new process with an
empty history. Close removes the tile, and its pane with it when it holds no
other. For the last tile of the session the entry is unavailable. The menu's
Rename tile and Move to workspace entries are shown but not available.

### Move between tiles and arrange them

Super and an arrow key moves the focus to the tile in the neighbouring pane in
that direction, and a click in a tile also focuses it. Super+Shift and an
arrow key moves the focused tile one place in that direction: the tile
exchanges places with its neighbour in the same row or column, steps out of a
nested split or stack to sit beside it, or, when moved across the direction of
the whole layout, takes a new row or column of its own. A tile already at the
end of its row or column, with no enclosing row or column to step into, stays
where it is. In a stack shown as a column of headers,
Super+Shift+Up and Down move the tile one place along the column, and in a
stack that shows a single header, Super+Shift+Left and Right move it one place
in the stack's order. The moved tile keeps the focus.

Each tile sits in a pane, a rectangle of the layout, and a pane can hold a
stack of several tiles, of which it shows one. Super+H starts a new shell in
a new pane beside the focused tile's pane, and Super+V in a new pane below
it; the new shell starts in the user's home directory. When the focused pane
already stands in a row of panes side by side, Super+H adds the new pane to
that row: the new pane is made as wide as the row's panes are on average, and
the others narrow in proportion, so a row of two equal panes becomes a row of
three. Otherwise Super+H halves the focused pane. Super+V does the same in a
column of panes one above the other. A tile in a stack is split as its whole
stack: the new pane goes beside or below the stack, never into it. Super+N
opens a new shell in the focused pane itself: the new tile
joins the pane's stack, and a pane that held a single tile becomes a stack of
two, shown as a column of headers above the open tile. In an empty pane,
Super+N starts the shell in the pane. Super+Tab and
Super+Shift+Tab open the next and the previous tile of the stack.

Super+S, Super+Shift+T and Super+E rearrange the split or stack that holds
the focused tile. Super+S makes it a stack shown as a column of headers.
Super+Shift+T makes it a stack that shows only its open tile, under a single
header carrying the tile's number in the stack; the other tiles stay in the
stack, Super+Tab and Super+Shift+Tab reach them, and Super+S shows their
headers again. A split that contains another split or stack cannot become a
stack, and the chord then has no effect.
Super+E lays the tiles one above the other when they are side by side, and
side by side otherwise, so it both turns a split and spreads out a stack.

Super+F zooms the focused tile to fill the workspace, and Super+F again
returns it to its place; a chord that changes the layout, such as a split,
returns it first. The other tiles keep running while it is zoomed.

A divider between two tiles can be dragged with the mouse to resize them, and
double-clicking it restores the even split. The RESET control on the top rail
asks for confirmation, then makes every tile on the workspace its even size
again and opens the first tile of each stack; it closes nothing.

A pane is never made narrower than 260 pixels, nor too short for its headers
and a body 54 pixels tall; these are the limits at 100 percent display scale,
and they grow with it. Dragging a divider stops at a limit, and a chord that
would take a pane past one has no effect: on a display 1280 pixels wide, a
row holds at most four panes side by side.

A hidden terminal keeps running and receiving output. Halcyon can release its
pixel buffers while retaining its transcript, then repaint when it becomes
visible. If there is no memory for that, the status bar says so, and the tile
returns by itself within about two seconds of there being enough: close
something, or end a program, to make room. If the status bar asks you to switch
away and back, do that to have it try again. The tile's program is alive all the
while. Text input is withheld until the tile has repainted.

When memory runs short, Halcyon gives up what it can draw again, such as its
stored letter shapes, before anything is refused. Nothing changes on the screen.

If memory runs out all the same, Halcyon keeps running on a reserve that it set
aside when it started. The status bar says `Memory is short; history stops
growing until some is free`. Until then each tile's history keeps its present
size: the oldest lines go as new ones come, and nothing on the screen is lost.
End a program or close a tile to make room. Halcyon sets a new reserve aside by
itself, and the histories grow again.

A new terminal is opened only if there is memory for its display. If none
comes back within about a second, the status bar says so and the empty pane
closes.

### Close a tile

Super+Shift+Q closes the focused tile. If a command is still running in it,
Halcyon first asks, in a dialog titled with the tile's name, whether to close
it: Cancel, the default, keeps the tile and its command, and Close tile closes
the tile and ends the command. Tab, Left and Right move between the two
buttons, Enter or Space chooses, and Escape cancels.

The `×` in a tile's header and Close in its header menu close the tile the same
way, asking the same question over a running command. A pane goes when its only
tile closes. The `×` refuses to close the last tile of the session, which is
reported as `FINAL TILE IS PROTECTED` on the bottom rail, and the menu's Close is
unavailable for it. Super+Shift+Q has no such restriction, and closing the last
tile with it ends the session.

The question is asked through the top rail. If the session's memory limit
leaves no room for that rail, the bottom rail reports `NO MEMORY FOR THE TOP BAR`.
Super+Shift+Q then does nothing for five seconds, and after that it closes
the tile without asking, whatever runs in it.

Super+Shift+Q never closes the console's tile, where the login prompt is
shown, in any profile, whether or not a session is running. Nothing changes on
the screen, and `tapestryd` reports `chord close refused` on the serial
console. The login prompt stays, and the next login starts a session as usual.

### When the display server restarts

The display is owned by `tapestryd`, the system's display server. If it stops
because of a fault, the system starts it again and the session continues. The
screen shows a plain field for a moment, and then the tiles return to their
places with their programs still running, their history kept, and the output
produced in the meantime added to it. No action is needed. The tiles of the
other workspaces return as they were when their workspace was last shown.

A tile that cannot return to its place is put where there is room, which can be
another workspace. If no workspace has room, its program keeps running without a
tile, and the bottom rail reports `TILES WAITING FOR ROOM`. Close a tile, and
the waiting one takes its place within a second.

A graphical program such as `gallery` or DOSBox-X opens its window again on the
new server, which may put it in a different pane. A program that draws through
Vulkan loses its graphics device instead; `vkquake` then exits and has to be
started again.

The display server also presents itself as files, which each login mounts at
`/dev/tapestry`. A shell that was running before the restart keeps the mount of
the server that stopped, so `cat /dev/tapestry/ctl` fails there; open a new tile
or, on a console login, log in again to have a working one. `halcyon layout
save` and `halcyon layout restore` make a connection of their own and work in
every shell.

A display server that keeps failing is started again three times, and a run of
60 seconds clears the count. After the last failure the display keeps showing
the plain field, and the serial console reports `warden: compositor gave up`.
The session waits for the server for at most 159 seconds and then ends. The
serial console still accepts logins, and restarting the machine brings the
display back.

### Use workspaces

A workspace is a separate arrangement of tiles, of which the display shows one
at a time. Super+1 to Super+9 switches to the workspace with that number and
creates it if it does not exist; a new workspace starts with an empty pane, in
which Super+N or the pane's Open shell control starts a shell. Super+Shift+1 to
Super+Shift+9 moves the focused tile to the workspace with that number,
creating it if necessary. The display stays on the current workspace, and the
focus goes to the tile that would have it if the moved tile had been closed.

Tiles on other workspaces keep running while they are not displayed. When the
last tile on a workspace closes, or moves to another workspace, while another
workspace still holds tiles, the workspace keeps an empty pane in its place,
and the session continues; keys typed while that pane has the focus are
discarded. A workspace that holds no tiles is removed when you
switch away from it, and the remaining workspaces keep their numbers. The top rail shows a numbered chip
for each workspace once there is more than one; clicking a chip switches to
it, and clicking the mark at the left end of the rail lists the workspaces.

`halcyon workspace 3` switches to workspace 3 from a shell or from
`~/lib/halcyon.rc`, creating it if necessary.

### Scroll back through a tile

Output that has scrolled off the top of a tile is kept in the tile's history,
which is reached through Normal mode. Press Escape to enter Normal mode: the
view stops where it is, and a block appears over the character at the shell's
cursor, or in the nearest line that shows when you had scrolled that away. The
keyboard now moves that block instead of typing into the shell. The
program goes on running, and what it prints is shown when you return. `i`
returns to the prompt and to typing.

`h`, `j`, `k`, `l` or the arrow keys move by a character or a line, and `w`, `b`
and `e` move by a word. Page Up and Ctrl-U move up half the tile's height, and
`gg` goes to the oldest line; Page Down, Ctrl-D and `G` go the other way. A
number typed first repeats a movement: `12k` moves up twelve lines. The view
follows the block.

To search the history, type `/` and the text to look for. The status bar shows
what you type, and the block moves to the first place after it where that text
occurs. Capital and small letters are different. Enter stays there; Escape goes
back to where you were. `n` goes to the next occurrence and `N` to the previous
one. A search that reaches the end goes on from the other end, and the status bar
shows `SEARCH WRAPPED`; when the text is nowhere, it shows `NO MATCH`. A search
finds text within one line, and only text that was there when you entered Normal
mode.

`v` starts a selection at the block, which then extends the selection as it
moves; `v` again, or Escape, ends it.

The mouse selects too, from Normal mode or while you type. Hold the left button
and drag over the text: the tile enters Normal mode with that text selected. Drag
to the tile's top or bottom edge and hold it there to go on through the history.
A double click selects a word and a triple click a line; hold the button on the
last click and drag to select by words or lines. In Normal mode a single click
moves the block and ends a selection. While you type, a single click on text
changes nothing.

Space and then `y` copies the selection to the session clipboard, or the line the
block is on when nothing is selected, and the status bar shows `COPIED`. Space and
then `p` returns to typing and pastes the clipboard into the line, as Alt-P does at
the prompt. While a command runs there is no prompt, and the status bar says so.
A copy takes at most 1 MiB. In a session without a clipboard the status bar shows
`NO CLIPBOARD IN THIS SESSION`. When a copy is refused, the selection stays.

The text cannot be edited, and a key that edits in Nora shows `READ ONLY` in the
status bar.

A tile keeps a limited amount of history, and the oldest goes first. When output
that arrives in the meantime pushes out the line you are on, the block moves to
the oldest line left and the status bar shows `HISTORY EXPIRED`.

Escape enters Normal mode only while the tile shows its ordinary screen; a
full-screen program receives Escape itself. Press Ctrl-Shift-Escape to read,
search and copy what a full-screen program shows: the program goes on running, and
Escape returns to it. If a program takes over the screen
while you are in Normal mode, you see it when you return. The text of a tile
whose program has ended can be read in the same way.

Reading a history takes memory for a copy of what is on the screen. When there is
not enough, the tile stays as it is and the status bar shows
`NO MEMORY TO READ THE HISTORY`.

The mouse wheel, or two fingers on a touchpad, scrolls the history of the tile
under the pointer without Normal mode. The first line in view stays where it is
while the shell prints more below it. A key typed into the shell returns the view
to the prompt. In a full-screen program the wheel does nothing. In Normal mode the
wheel moves the view, and the block goes along when its line would leave the view;
a selection then grows or shrinks with it. When the tile changes its size, the block
and the selection stay on their text, and the view goes to the block.

### Read the mode indicator

The bottom status bar shows the focused tile's interaction mode in a filled
chip. `NOR` uses the normal accent when Halcyon is navigating the transcript;
`VIS` uses violet while a transcript selection is active, and `CMD` is shown
while you type a text to search for. Otherwise the chip shows the mode that the
program in the tile reports. Nora reports its own: `INS`, `NOR`, `VIS`, or `CMD`
while you type a command. The words `read only`
stand to the left of the chip when the program says that its text cannot be
changed. `APP` means that the program has the keyboard and reports no mode, as
most programs do; a shell shows it too. `APP` does not mean that the application is in Insert mode.
For a program that draws its own tiles, the chip shows that program's mode while
one of them has the focus.
The chip follows keyboard focus, rather than the pointer. It uses the same
colour roles as Nora and includes a text label, so colour is not the only cue.

Nora also shows its mode inside its tile. A program reports its mode through the
session's clipboard service. Where that service is off, as it is unless the
system was built with it, the chip shows `APP` for Nora too. After a trusted
screen the chip shows `APP` until the program next reports a mode. The chip adds
no clipboard actions.

### Let a program with its own window use the clipboard

Press a key or click in the program's tile. A program that draws its own tile can
read or replace the session clipboard only while its tile has the focus, and only
after a key press or a click there since it got the focus. Until then its copy and
paste commands are refused. Moving between two tiles of the same program keeps the
access; when the focus goes to another program, or a trusted screen appears, the
next key press or click gives it back.

A window that opens while you are typing receives the keys you type from then on,
and with them this access.

### Paste into a shell

Press Alt-P at a shell prompt. The text on the session clipboard lands in the line
at the cursor, and nothing runs until you press Enter. Pasted lines stay together,
so Enter runs them all.

The shell pastes all of the text or none of it. It says why above the prompt when
the line would pass its 64 KiB limit, or when the text has a tab or control
character. Pressing Enter or Ctrl-C before the text arrives cancels the paste.
Ctrl-Y still brings back the last text you cut in that shell.

### Copy and paste in Nora

Nora has a register of its own beside the session clipboard. Press `v` to start a
selection and extend it with the movement keys. `y` then copies the selection into
the register, `d` cuts it into the register, and `p` pastes the register. The
register belongs to that one editor and ends with it, and these keys leave the
session clipboard as it is.

To take text to another tile, press Space and then `y`: the selection goes to the
session clipboard, and Nora's status line shows `copied to the clipboard`. The text
can be pasted elsewhere after Nora has ended, until you log out. Space and then `p`
pastes the session clipboard at the cursor, whichever program put it there, and a
single `u` takes the whole paste back.

You can go on editing while a paste is on its way. The text goes into the buffer
that asked for it; when Nora shows another buffer by then, nothing is pasted, and
the status line says so. A copy or a paste that fails also leaves the buffer and
the register as they were, and the status line names the reason:

| Message | What to do |
|---|---|
| `no session clipboard here` | The session has no clipboard, or Nora runs outside a graphical session. `y` and `p` still work within the editor. |
| `nothing selected to copy` | Select the text with `v` first. |
| `clipboard: too large to copy` | Select less: a copy takes at most 1 MiB. |
| `clipboard: that selection is not plain text` | Leave out the control characters. Tabs and line ends are accepted. |
| `clipboard: the copy may or may not have landed` | The connection ended before the answer came. Copy the text again. |

### Open a menu on an object

Programs that write Beacon mark some of what they print as objects: a file
name printed by `ls` is a path object, for example. In Normal mode, `]o` and `[o`
go to the next and the previous object, which is underlined, and Enter opens a
menu of commands for it; a left click on an object opens the same menu when you
release the button. Choosing a command types it into the tile's shell, in place of
anything partly typed there, and runs it on exactly the object the menu names. While
a command or a full-screen program runs there is no prompt to type it at, and the
status bar shows `NO PROMPT TO RUN AT`.

| Object | Commands |
|---|---|
| A path | `ls`, `cat`, `view`, `gallery`, `stat`, `cd`, `edit` (in `nora`), `hexdump` |
| A process | `kill` |
| A URL | `fetch` (with `wget`) |
| A saved layout | `restore`, `save`, `delete` |

In a menu, a left click chooses a command. The arrow keys or `j` and `k` move
the selection, and Enter chooses it. Escape, or a click outside the menu,
closes the menu without running anything. The commands come from the file
`/lib/beacon/verbs`.

### Clear the screen and delete a tile's history

`clear` empties the tile's view and starts the next output at its top. The
text it erases is not lost: it is moved into the tile's history, above the
view, where Normal mode reaches it. A program cannot delete the history: the
escape sequences that discard the scrollback in other terminals act in
Halcyon as `clear` does.

Super+K deletes the focused tile's history: every line above the tile's
current screen, including earlier output of a command that is still running.
It does not ask for confirmation and cannot be undone. The screen itself is
left as it is, so `clear` followed by Super+K leaves an empty tile. A running
program is not affected, and new output starts a new history.

The history is also limited in size. The session shares one budget among its
tiles, so a tile that produces a great deal of output, or the opening of more
tiles, can remove a tile's oldest lines.

### Look up the keys

Super+/ opens the key reference, a dialog that lists the chords for moving
the focus, arranging and closing tiles, the history, the theme, the scale and
the reference itself, each with the keys bound to it; the `?` control on the
top rail opens it as well. The workspace chords, Super+1 to Super+9 with and
without Shift, are not listed. The arrow keys, `j` and `k` scroll the
reference, Home and End jump to its ends, and Escape, Enter or Space closes
it. The keys it shows are read from the compositor's bindings each time it
opens, so a changed binding appears there.

### Choose the keyboard layout

The top rail shows the short name of the keyboard layout in use beside the clock, for
example `US` or `CZ`. Clicking the name opens a menu of the installed layouts, in
which a check marks the one in use. The arrow keys and Enter, or a click, choose
another. It applies at once to every program and to the trusted screen, and it is
saved in `~/lib/halcyon/keymap` for your later sessions. The login prompt always
uses the machine's own layout.

In the Mac app the menu begins with As on the Mac, which is the setting until you
choose another. It follows the layout of the Mac, also when that changes while the
system runs.

The right Option key, on other keyboards the right Alt key, types the third
character of a key where the layout has one, such as `@` on the Q key of a German
keyboard. The left key is Alt. Both Option keys type letters in the menu gives the
left key the same use, and in such a layout neither key is Alt then. Choosing the
line again undoes it.

An accent key types nothing by itself. The accent appears on the letter typed
after it, and pressing the key twice, or the space bar after it, types the accent
alone. Shortcuts follow the printed letters: Super+Q is the key labelled Q.

The `legacy` profile has no top rail. There the first line of
`~/lib/halcyon/keymap`, for example `cz` or `cz both`, sets the layout from the
next session on. The names are those of the files in `/lib/keymap` of the boot
image. A layout file that you add on the disk is not used.

### Change the theme and the size of the display

Super+T opens the theme picker, which the theme control on the top rail also
opens. The arrow keys or `j` and `k` move through the installed themes, and
Enter or Space applies the selected theme at once to the whole session. The
choice is saved in `~/lib/halcyon/theme`, so later sessions start with
it. Escape closes the picker without changing the theme.

Super+= enlarges everything on the display by 25 percent, up to 200 percent,
Super+- reduces it, down to 100 percent, and Super+0 restores the scale
measured from the display. The scale applies to the whole display. A scale
chosen with these keys stays after you log out, on the screen where you log
in, and the next session starts again at the scale measured from the display.

### Save and restore layouts

A layout is a saved arrangement of tiles together with the command each tile
runs. Save the current arrangement under a name, and rebuild it later:

```sh
halcyon layout save work
halcyon layout restore work
```

`halcyon layout save` writes `~/lib/halcyon/layouts/work`. `halcyon
layout restore` looks for the name in that directory first, then in
`/lib/halcyon/layouts`, which holds the layouts supplied with the image;
restoring builds the saved tiles beside the existing ones and starts each
saved command in its tile. `halcyon layout list` lists both sets, with each
name as a layout object whose menu offers restore, save and delete, and
`halcyon layout delete work` removes a saved layout. A name is a single file
name made of letters, digits, `.`, `_` and `-`, and does not begin with `.`
or `-`. Restoring a name found in neither directory reports that no layout of
that name exists, and deleting a layout supplied with the image is refused,
because `halcyon layout delete` removes only layouts saved in
`~/lib/halcyon/layouts`; both exit with status 1.

A saved command is one program and its arguments, separated by blanks. The shell
runs it in your home directory as it runs a command typed at the prompt, except
that nothing in it is interpreted: quotes, `$` and `;` reach the program as they
are.

To arrange tiles at every login, put the commands in `~/lib/halcyon.rc`.

### Default chords

| Chord | Action |
|---|---|
| Super+Left, Right, Up, Down | Focus the neighbouring pane |
| Super+Shift+Left, Right, Up, Down | Move the focused tile |
| Super+H | Start a shell in a new pane beside the focused one |
| Super+V | Start a shell in a new pane below the focused one |
| Super+E | Turn the split, or lay a stack's tiles side by side |
| Super+N | Open a new shell in the focused pane's stack |
| Super+F | Zoom the focused tile, or return it |
| Super+S | Make the split or stack a stack with a column of headers |
| Super+Shift+T | Make the split or stack a stack that shows one tile |
| Super+Tab, Super+Shift+Tab | Open the next or the previous tile of the stack |
| Super+Shift+Q | Close the focused tile |
| Super+K | Delete the focused tile's history |
| Super+T | Open the theme picker |
| Super+/ | Open the key reference |
| Super+=, Super+-, Super+0 | Enlarge, reduce or restore the display scale |
| Super+1 to Super+9 | Switch to that workspace |
| Super+Shift+1 to Super+Shift+9 | Move the focused tile to that workspace |

### Normal-mode keys

| Key | Action |
|---|---|
| Escape (while typing) | Enter Normal mode |
| Ctrl-Shift-Escape | Enter Normal mode over a full-screen program too |
| `h` or Left, `l` or Right | Move back or forward a character |
| `k` or Up, `j` or Down | Move up or down a line as displayed |
| `w`, `b` | Move to the next or the previous word |
| `W` | Move to the next word, counting only blanks as breaks |
| `e` | Move to the end of the word |
| `0` or Home, `$` or End | Move to the start or the end of the line |
| Page Up or Ctrl-U, Page Down or Ctrl-D | Move up or down half the tile's height |
| `gg`, `G` | Move to the oldest or the newest line |
| A number and `G` | Move to that line, counting from the oldest |
| A number and a movement | Repeat the movement |
| `v` | Start or end a selection |
| Escape (in Normal mode) | End the selection; over a full-screen program, then return to it |
| Space, `y` | Copy the selection, or the line, to the session clipboard |
| Space, `p` | Return to the prompt and paste the session clipboard |
| `/`, text, Enter | Search for the text |
| `n`, `N` | Go to the next or the previous match |
| `]o`, `[o` | Go to the next or the previous object |
| Enter | Open the menu for the object, or for the first on the line |
| `i` | Return to the prompt |

### Files

| File | Purpose |
|---|---|
| `~/lib/halcyon.rc` | A Utopia script run at session start in place of the tour |
| `~/lib/halcyon/theme` | The theme chosen in the picker |
| `~/lib/halcyon/keymap` | The keyboard layout chosen on the top rail |
| `~/lib/halcyon/profile` | `legacy` or `instrument`, overriding the image's profile |
| `~/lib/halcyon/layouts/` | Layouts saved with `halcyon layout save` |
| `/lib/halcyon/layouts/` | The layouts supplied with the image, including the tour's |
| `/lib/halcyon/themes/` | The installed themes |
| `/lib/beacon/verbs` | The commands offered on objects |

## Technical Details

### The session and its processes

After a successful login, `login` starts the session compositor, `halcyond`,
running as the user who logged in. The compositor connects to `tapestryd`, the
system's display server, which owns the display, the keyboard and the mouse,
and asks it for the whole screen. The console renderer that drew the login
prompt stays behind the session until the session ends.

Each tile is backed by a terminal process, `kaua-term`, which the compositor
starts as the same user. The terminal owns a pseudo-terminal, runs the tile's
program on it, and forwards the program's screen to the compositor as a stream
of records. A tile's program therefore runs as the user, with the user's
authority. The program a terminal starts is always the shell. For a tile with
a saved command it is `ut --run` followed by the command's words: the shell
sets the terminal up, runs that one program, and exits with its status.

The compositor lays out and draws every tile from those records. Because each
tile's output is parsed in the compositor, a malformed stream from one tile is
contained there: the tile is frozen with its last frame and marked as crashed,
and the other tiles and the session continue. When the session's last tile
closes, on whichever workspace it was, the compositor exits, and `login` treats
that as the end of the session.

### Keys, chords and the focus

`tapestryd` routes every key. While Super is held, every other key belongs to
the compositor and none reaches a tile, whether or not the key is bound to an
action. A program in a tile therefore never sees a chord, and nothing it
writes to its terminal can act as one. Other keys go to the focused tile.

The bindings are a table in `tapestryd`, which publishes the bindings in force
as a file; the key reference and the hints on the bottom rail are built from
that file, so they change with the bindings. The theme picker, the key
reference, Super+K and Super+Shift+Q are carried out by the session
compositor: `tapestryd` delivers those chords to it through the top rail. The
legacy profile has no rails, so there the first three chords have no effect,
and `tapestryd` closes a tile on Super+Shift+Q itself, without asking. In every
profile, `tapestryd` refuses Super+Shift+Q for a pane that holds a surface of
the system's rather than of a user's session, such as the console renderer's.

Keys reach a tile's program in the order they were typed, Ctrl-C included. When
a program that reads its terminal raw stops reading, and its terminal holds as
much input as it can, Ctrl-C waits behind the keys typed before it, as it does
on Linux. Close the tile to end such a program.

### Rich text and the character grid

A session tile's terminal tells the programs it runs, through the `BEACON`
environment variable, that it renders the rich tier. Programs that support
Beacon, such as `ls`, `ps` and `manual`, then emit its markup alongside their
text, and the compositor draws headings, tables, emphasis, framed passages
and objects from it. Output without markup is drawn as a terminal view, a
block set in a fixed-width typeface on the theme's terminal background, in
which columns line up as the program laid them out. The shell marks its
prompts and the commands typed at them, and the compositor sets those in
proportional type.

A program that switches the terminal to its alternate screen, as full-screen
editors and monitors do, is drawn as a character grid in a fixed-width
typeface until it switches back.

### History and the view

A tile's history, its transcript, is held by the compositor. Lines enter it
when they scroll off the top of the terminal's screen, and when a program
erases the whole screen, as `clear` does, the erased rows are moved into it
first. An erase of the whole screen also pins the view, so that the next
output starts at the top of the tile, clear of the history above it; the pin
is released when output next scrolls the screen. The escape sequences that
other terminals use to discard their scrollback, erase-scrollback and the full
reset, act in Halcyon as an erase of the whole screen and delete nothing from
the transcript.

The screen below the history belongs to the running program, which can
overwrite or erase it at any time, as in any terminal; only what leaves the
screen by scrolling or by a whole-screen erase is kept. Super+K is read from
the keyboard by the compositor and has no equivalent a program could send,
which is why a program cannot delete the transcript.

The session's transcripts share one memory budget. When the budget is
exhausted, the oldest lines are removed first.

The pixel buffers used to display a terminal have a separate lifetime and
budget from its transcript and private heap. Hiding a tab can release these
shared mappings without erasing text or suspending the program. Revealing it
creates fresh buffers and paints the retained terminal state before accepting
input. Other graphical applications keep their own buffer policy.

### When a tile's program ends

Under the Instrument profile a tile whose program exits is kept, with its
last output, until the user restarts or closes it. A restart starts the
tile's command again as a new process in the same place, with an empty
history. Under the legacy profile a tile whose program exits with status 0
closes, and one whose program fails or whose stream breaks is frozen until it
is closed.

`Ctrl+Z` in a tile that was started with a command stops the program, if it
reads the terminal by lines, and leaves a prompt in the tile. `fg` continues
the program there. The tile belongs to the shell from then on and stays open
when the program ends.

Closing a tile closes the compositor's channel to its terminal. The terminal
then ends the shell with a kill that cannot be caught, and exits once the shell
has exited. A terminal still running two seconds later is killed by the
compositor. The end of the terminal is a hangup: the command in the
foreground receives the `tty:hup` note and ends unless it handles the note. A
job running in the background receives no note and keeps running, although
its terminal is gone: a read from the terminal returns the end of the input,
and a write to it fails with `EIO`, on which many programs end. What still runs
ends when you log out, as every program that was started since you logged in.

A logout waits until the files of the home directory are closed, for ten seconds
at most. After that `login: logout: the home is still in use after 10 s; its
server is ended` appears on the console, the logout goes on, and the next login
opens the home directory anew. What programs had written is not lost.

### Workspaces

`tapestryd` keeps each workspace as a separate tree of tiles. Only the active
workspace is displayed; the tiles of the others stay alive with their last
frame and receive no redraws until their workspace is shown again. A
workspace is identified by its number, from 1 to 9, and an empty workspace
other than the active one is removed at the next rearrangement.

The console's own renderer keeps a hidden place in the top row of workspace
1, where every session starts, and the session's tiles share that row with it.
`tapestryd` marks an empty pane it makes on its own account -- a new
workspace's pane, or the pane a workspace's last tile leaves when it closes or
moves away -- and the session compositor starts no shell in a marked pane
until it is asked, by Open shell or by Super+N. A pane made by a split, or
built by `halcyon layout restore`, is unmarked, and its program starts at
once. A tile that is the last on its workspace leaves a marked pane
behind only while a tile on another workspace keeps the session going; the
session's last tile of all closes outright. Without the kept pane, the
workspace would hold only the console's hidden place, and the keys typed there
would reach the console's renderer instead of the session.

When the session ends, `tapestryd` closes the marked panes and displays
workspace 1, and the other workspaces, now empty, are removed. The
login prompt is therefore shown, and receives the keys, whichever workspace the
session ended on.

### Restarting the display server

`warden`, the program that starts the device drivers, also starts `tapestryd`
and waits for it. When `tapestryd` fails, `warden` starts another after a short
delay, which grows with each failure. `lictor`, which owns the graphics device
itself, releases everything the failed server held on the device, shows the
plain field, and admits the new server once the kernel names it as the
display's compositor.

The session compositor keeps what a restart must not lose: the terminals, their
transcripts and a copy of each workspace's arrangement as it was last shown.
Only the pixels belonged to the display server. While the server is gone, the
session compositor continues to read its terminals, so that no program stops on
a full terminal, and it draws nothing. Once the new server accepts it, it builds
each workspace again from its copy, gives every tile a new surface, and draws
the tiles from their transcripts. If that server also fails before the work is
finished, the session compositor discards the work and repeats it on the next
one.

A mount belongs to the namespace in which it was made and names the server that
answered at that time. The session compositor mounts the new server at
`/dev/tapestry` in its own namespace, which each terminal started afterwards
copies. A program that is already running has its own copy, which nothing
outside the program changes, and therefore keeps the mount of the old server.

### Profiles

The profile is one word, `instrument` or `legacy`, read at session start from
`~/lib/halcyon/profile` or, when that file is absent or holds neither word,
from `/lib/halcyon/profile`. It selects the layout of the session's chrome, its
typefaces and its sizes. The Instrument profile adds the rails, the key
reference, the theme picker, the confirmation dialogs, the empty pane's Open
shell control and kept tiles; the
legacy profile keeps the earlier status bar and closes a tile whose program
exits cleanly.
