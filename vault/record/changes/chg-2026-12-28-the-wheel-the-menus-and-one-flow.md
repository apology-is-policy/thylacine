---
id: chg-2026-12-28-the-wheel-the-menus-and-one-flow
type: chg
title: "The wheel scrolls a session tile, the pointer chooses in its menus, and history and screen are one flow"
date: 2026-12-28
arc: arc-mac-runner
commits: ["9af285b27"]
touched:
  - sub-halcyond
  - sub-tapestryd
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-28
---
The operator tried the Mac app and wrote that scrolling with the touchpad does not scroll the panes. No wheel event had ever moved a tile's history; Normal mode was the only way into it.

The view that one scrolls to is held by its first line of text. The first form held it by a distance from the end, and the picture moved with every line that the program wrote.

An independent review (QQQ) found that a click used the state of the moment and not the last paint: a menu of the next object opened when a row had left the screen in between. The width, the open block and the count of rows are kept with each paint now.

The compositor takes a surface away when 128 events lie unread in it. A flick of the wheel is more than that. Unread steps are one event now.

The operator wrote that the object menus appear on a click, and scroll, but cannot be clicked. The pointer was looked up nowhere in them.

A menu that chooses by the pointer can be made to choose what nobody meant: by the second press of a double click, by a menu that opens under a resting pointer, by a press that the compositor sends to a card which the display does not show yet. The pointer has no effect until it has moved by more than 8 logical pixels from where the menu found it, and the compositor swallows the press in an unseen card.

A tile that lost its surface used to end the whole session. It keeps its program and waits for a pane, as after a restart of the compositor.

That cure held in every test on the host and failed in the first virtual machine. The compositor closes the pane and sends the end of the surface's events, and halcyond reads the two on different paths. When the list of panes came first, a tile without a pane counted as closed by the user, and its program was hung up. The list ends no tile now. A pane that is closed tells its surface so, and a surface that was taken has no more events; the two are told apart there.

A guest's picture showed it first: while one reads the middle of a long output, its command ends and a gap opens between two of its lines. The history had a layout of its own, block by block, and rows went into the block that was open when they left the screen, not into their own command's.

The live screen was the measure: it looks as it did, and the history is laid as its continuation. In a tile the six pixels between two commands are gone with that; behind a failed command's exit there is still a gap.

The test that found most of what was wrong tells a tile of a few rows and one of 480 the same random session and compares every line, ground, rule and exit. As long as its programs were tidy it was green too early. With frames left open, zones in zones and lines written over it found an exit in the wrong place that every tile had, and a rule that was drawn twice.

A review question asked of the own work before the review found that a history of empty lines was walked for each block at each paint; one pass does it now.

A second review (SSS) found that the bound on a block of empty lines tore the end off a long command: its last rows went into the next prompt's block, behind its own badge. The bound counts the lines that came after the block was closed now. It also found code that looked an object up in a full-screen program and that nothing ever reached. Making it work would have typed a shell's command into an editor; it is gone.

The work met another's on its way here: frames that keep only the lines they show. There the height of a long output was guessed, since it was not known before the paint. It is known now, and the guess went.

A third review (TTT) read that join. A reader inside a picture higher than the tile was held by a line far away, for no line was in view; the picture holds the view now, and the keyboard's cursor can stand on one, which it never could. It weighed a history against what it is charged, and a table took up to five times that. It wrote a word in front of a table on the same line, and the word was gone. The last two are as old as the tiles.
