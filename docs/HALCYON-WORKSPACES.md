# Halcyon workspaces -- RATIFIED 2026-09-15: mechanism (A), live roots

**Status: RATIFIED SCRIPTURE 2026-09-15 (operator vote, AskUserQuestion):
mechanism (A) with the section 4 defaults package accepted AS PROPOSED.
Not yet built -- the build is W-1..W-3 (section 5).** The record of how it
got here follows; the 2026-09-02 vote had DEFERRED the model, and this
document did the research that fork needed. The 2026-09-02
vote deferred the workspace model ("one filled indicator" over "pulling the
workspace model forward" -- HALCYON.md 13's status-bar slots), and a vote
that defers is a decision, so this document does the research the fork
needs and stops. It exists because the composition mockup
(`docs/halcyon_text_composition_mockup.png`) shows the bar with three
workspaces (`1` filled, `2 3` idle) and the live rendering shows one --
the last mockup delta with a real mechanism behind it, and the one delta a
renderer must never fake (the live-fact rule of the welcome).

## 1. The question

What is a workspace in Halcyon, where does the bar's list come from, and
what does switching do? HALCYON-VISUAL 6 fixes only the rendering (the
active indicator filled `ember` with `status_bg` text, the idle ones
`status_idle`), and HALCYON.md 13 says "until H-4's layouts supply the
list". H-4 landed (named layouts saved and restored by the session tool;
`halcyon layout save|restore|list`), so the phrase now admits two readings.

## 2. Prior art

- **Plan 9.** rio has no workspaces; the idiom is nesting (a rio inside a
  rio window) and acme's columns (spatial, one screen). Nothing to inherit
  for the model itself; the naming and the bar are ours.
- **i3 / sway (the SOTA for tiling).** Numbered workspaces per output, each
  its own container tree; switching to a number that does not exist
  creates it; an empty workspace that loses focus vanishes; `move
  container to workspace N`; the bar lists them, the focused one
  highlighted; `append_layout` restores a saved tree INTO a workspace.
- **tmux.** Windows within a session: numbered, optionally named, each a
  pane tree; `select-window` / `new-window` / `move-window`; the status
  line lists the windows with the current one marked; a saved session
  (tmux-resurrect) records every window.
- **GNOME.** Dynamic workspaces with a trailing empty one -- the i3 rule
  from the other side.
- **Fuchsia / Genode.** No workspace at the compositor: policy lives in a
  layouter component above the display server. Thylacine's split is the
  same shape -- tapestryd owns the tree, halcyond owns the chrome -- so a
  workspace belongs to the tree (tapestryd), its listing to the bar.

## 3. The two readings, with fit and cost

**(A) Live workspaces (i3 / tmux):** a workspace is a live pane tree; the
display shows one; the others keep their surfaces alive and dormant.
Switching moves the display between trees and disturbs no process.
Fit: the compositor ALREADY has the machinery -- the d-1b backgrounding
stamps a leaf zero-rect + dormant (no FRAME ticks, no CONFIGUREs, its
pixels kept) and un-stamps it the reconcile it returns; a workspace switch
is that stamp applied per root. Cost: a `roots` vector + `active` on the
layout, `recompute` tiling the active root only, the chords, the layout
file's header line, the bar's two numbers, a bound on the count. One
tapestryd chunk, one halcyond line, one gate leg.

**(B) Layout-named workspaces:** the bar lists the NAMED LAYOUTS (device
tier + session tier), the active one being the last restored; switching
= `halcyon layout restore <name>`. Fit: nothing new in the compositor.
Cost: a "switch" SPAWNS the layout's tags (acme's tag-is-the-command-line)
and abandons the live tree -- a workspace that forgets what was running in
it is a layout menu, not a workspace; and the bar would count files, not
places, so the mockup's `2 3` would name things the user has not opened.

**Recommendation: (A), with (B) as the naming.** A workspace is a live
tree; a layout is what you restore INTO one; a workspace restored from a
named layout carries that name (tmux window names) for a later bar that
shows names beside numbers. This is the i3 + tmux consensus, it reuses the
one mechanism the compositor already audited for dormancy, and it keeps
the H-4 file format at v1 (a save is the active workspace's tree).

## 4. The mechanism (A), sketched against the tree as built

- `Layout.roots: Vec<usize>` (one per workspace, in order) + `Layout.active:
  usize`; `root` becomes `roots[active]`. `recompute` tiles the active root
  at the display; every other root's subtree is stamped backgrounded and
  zero-rect (the d-1b arm, one predicate wider: "hosted by a session while
  the console is up" OR "in an inactive workspace"). Focus is per
  workspace (remembered on switch, the i3 rule).
- **Switch** = a structural reconcile: the leaving tree's surfaces go
  dormant (no CONFIGURE fan to them; they keep their last present); the
  arriving tree's surfaces get their CONFIGUREs (a same-size one is the
  redraw request; the atlas F1 rule holds -- a dormant surface paints
  nothing until asked). The Direct/Composed decision reads the active root
  only. The `layout` file's header grows `workspaces <list> active <n>`;
  the per-pane rows are the active root's (the D decision's file-walk
  keeps working unchanged); a `workspace/<k>` subtree is NOT proposed --
  one line is enough for the bar and the tool.

  **The channel's exact spelling, amended by the S4 ratification.** It was
  `workspaces N active K`, with N the COUNT and K the active INDEX plus
  one. Once the set is sparse a count can no longer label the chips -- a
  bar told "3" cannot know whether that means 1,2,3 or 1,3,4 -- so the
  token after `workspaces` is the ASCENDING COMMA-SEPARATED LIST of the
  live numbers (no spaces, each 1..=9, never empty: there is always at
  least one workspace), and `active` is the active workspace's stable
  NUMBER rather than a position. The count is the list's length, so
  nothing is lost. A header whose `active` is absent from its own list is
  refused WHOLE by the reader, exactly as the old `k > n` pair was: a bar
  that lights a chip with no workspace behind it is worse than a bar that
  keeps its default.

  This is a format change on a ratified channel, so it is named here
  rather than left to the diff. An older reader fails CLOSED on it -- the
  list does not parse as an integer, so `parse_workspaces` returns None
  and the bar holds its default -- which is the honest degradation, and
  both ends ship together in one image regardless.
- **Chords** (free in the default table): Super+1..9 switch to workspace
  N, **creating it if it does not exist**, and Super+Shift+1..9 move the
  focused leaf there. Keycodes 2..10 are unbound today.

  The earlier rule -- "creating it when N == count + 1" -- is RETIRED with
  the S4 ratification, and it is worth saying why it existed and why it
  was wrong. It existed to keep a DENSE vector hole-free, which is a
  property of the representation, not of the design; and it was attributed
  to i3, which does no such thing -- i3 creates workspace 5 on Super+5
  whether or not 2, 3 and 4 exist. With a sparse set numbered by identity
  the constraint buys nothing, so the ratified choice makes the switch
  SIMPLER rather than more complex. The bound is still `MAX_WORKSPACES`
  = 9, which the digit row enforces on its own.
- **Vanishing**: an inactive workspace with no hosted leaf **and no
  RESERVED leaf** is dropped at the next reconcile (i3); the active one
  never is. **A consequence worth stating, because it surprises**: the
  reconcile a switch triggers is "the next reconcile", so merely PASSING
  THROUGH an empty workspace does not leave it behind -- switching 1 -> 2
  -> 9 lands on a set of {1, 9}, not {1, 2, 9}, because 2 was empty the
  moment it stopped being active. Measured, not reasoned: a battery leg
  asserted {1,2,9} and the gate corrected it. The reservation half is round 1's S5: H-4d stamps
  `creator_conn` (and the claim mint a one-shot token) on the empty
  skeleton a restore tool builds, precisely so the session's own
  compositor cannot fill it mid-build -- and a rule testing only for
  HOSTED surfaces destroyed exactly what that reservation protects.
  **A workspace's NUMBER is its identity, and a vanish never renumbers
  the survivors (operator-ratified 2026-09-15, round 1 S4).** Identity was
  the VECTOR INDEX until then, so dropping an empty middle workspace
  shifted every higher one down and the user's Super+3 stopped reaching
  their work -- it made a fresh empty one instead. Both cited precedents
  refuse that: i3 treats workspace numbers as NAMES rather than
  positions, and tmux keeps stable numbers with gaps
  (`renumber-windows` is opt-in and off by default). So `Workspace`
  carries a `number` (1..=9) and the set is SPARSE: 1, 3, 4 is an
  ordinary state, not a broken one. **Bound** (I-32):
  `MAX_WORKSPACES` = 9 -- Super+N is the whole keyboard's worth, and a
  hostile client's `workspace` verb cannot mint more. **The verb's home,
  ratified 2026-09-15 after an architecture review**: the `layout` file,
  authorized by PRINCIPAL (`Renderer`, or a `Session` whose principal hosts
  a tile anywhere in the tree) -- NOT the conn-scoped seat `scale`/`theme`
  carry. Those two are seat-gated because two painters must agree on one
  rendering contract; there is no second painter for "which workspace is
  shown". `zoom` is the precedent: the same blast radius (one leaf fills the
  display, every other tile vanishes), authorized on `layout` by owning one
  tile. The earlier phrase here -- "the seat class, like `scale`" -- was an
  analogy from surface form rather than cause, and it produced W-1b's
  mis-measurement before it was caught.
- **The bar**: `StatusModel.workspaces`/`active` (already fields, 1/0
  today) read from the header line by the session's reconcile; the
  rendering is unchanged (HALCYON-VISUAL 6). The console (pre-login
  halcyond) shows one.
- **H-4**: `halcyon layout save <name>` saves the ACTIVE workspace's tree
  (v1 format, unchanged); `restore` rebuilds into the active workspace.
  `halcyon.rc` may `halcyon workspace N` (a new tool verb, the seat-gated
  `layout` verb behind it) before a restore to fill several. **CORRECTION
  (2026-09-15, operator-ratified after an architecture review):** an
  earlier revision of this bullet said the tool must reach the switch
  "THROUGH halcyond, the way the theme picker's word already travels."
  Both halves were wrong. The picker is a menu INSIDE halcyond, and
  `write_user_pick` is halcyond WRITING `$HOME/lib/halcyon/theme` -- the
  precedent runs in the opposite direction, and halcyond posts no service
  at all. The tool reaches the switch DIRECTLY, because the verb now lives
  on the `layout` file, which a `Session(principal)` conn already drives
  (HALCYON.md 13.7's ratified route, the one `halcyon layout restore`
  uses at every session start). Saving every workspace at once (a v2
  format with a `workspace` header) is named, not proposed.
- **Under a session**: the workspaces are the SESSION's (the console leaf
  stays backgrounded in every one, as today). On logout the tree collapses
  to the console as today, workspaces and all. **As built (2026-09-29)**: a
  root the tree mints for a workspace -- a new workspace's empty pane, or
  the empty root a Super+Shift+N move leaves behind -- records the declared
  session's principal as its owner (H-4b-2's stamp; the environment's 0
  when no session is declared), read fresh at each mint. An
  environment-owned empty root was one the session could neither bind its
  placard to (HALCYON-INSTRUMENT 14.6) nor mint a placement claim on, so a
  new workspace showed neither the placard nor its Open shell. The logout
  reap hands such a root back to the environment.
  **As built, round 4 (2026-09-29)** -- the rule that follows replaces an
  earlier one keyed on the tree's SHAPE (a lone empty root waited), which
  swallowed a one-leaf `layout restore` onto a new workspace: the
  placeholder is hosted INTO the fresh root, `split` nests it with the
  anchor, it closes, the container dissolves, and the anchor became a lone
  empty root that waited behind a placard. The rule now keys on how a pane
  came to be:
  - **A fresh pane** is an empty leaf the tree made so a workspace has a
    pane -- a new workspace's root, the pane a Super+Shift+N move leaves,
    the pane a close keeps (below). Nobody asked for a tile there. The
    `layout` dump marks it ` fresh` (TAPESTRY 18.5) and halcyond's
    `plan_tiles` fills it only when asked. The placard's Open shell asks
    (halcyond's `opened`); so does Super+N on the pane under a session,
    which clears the mark in the compositor -- no geometry changes, so the
    compositor fans the TEV_LAYOUT itself -- and which is the ONLY ask under
    the legacy profile (no placard there). Hosting a surface in the pane
    clears the mark (the restore above). A split leaves the target as it
    was: the new half is filled as before, and the placard stays. Left empty, a fresh pane's
    workspace vanishes (the i3 rule above).
  - **The last usable pane stays.** While the session goes on -- a surface
    of the declared seat is hosted outside the closing pane -- a pane whose
    tile closes stays, EMPTIED IN PLACE under a new id and fresh, when every
    other leaf of its workspace hosts a system surface (a root, or the root
    row's [console, tile]); a Super+Shift+N move of such a pane leaves a
    fresh pane in its place. The new id matters: halcyond's `closed` set
    would refuse a Super+N ask on the old one. Without it, closing
    workspace 1's last tile while workspace 2 held tiles left [console] as
    workspace 1's root, framed, with the focus on the console leaf, so the
    keys went to the hidden console renderer. The seat's last tile of all
    still closes outright, and the session ends (halcyond exits with no
    tiles, once it has read the layout again: a pane split beside that tile a
    moment before is opened, and the session goes on). The seat's own teardown never keeps a pane; another conn's
    (a program's window, a restore tool's placeholder) keeps one like any
    close, since a plain close would leave an unmarked empty pane the
    session fills unasked.
  - **The focus never rests on the console leaf** while the session holds
    the display: with no session tile visible, the first leaf of the active
    root that is not backgrounded takes it (an empty pane, whose keys are
    dropped). **The console leaf never moves**: Super+Shift+N refuses a
    backgrounded leaf. After a move the focus goes to the tile that has it
    after a close: the one the moved tile's stack or split opens next. However the
    focus moves, every stack and tab above the focused tile opens on it.
  - **The departure** (the declared seat's conn closes, or `session off`):
    the fresh panes close and the workspace holding the console renderer's
    leaf becomes the active one; the reap drops the others, now empty. So
    the login prompt shows, and takes the keys, wherever the session last
    stood. It says nothing, even in test builds: `login` prints its prompt
    as it runs, and a line said there could tear the prompt at the UART.
  - **A takeover** (a declaration from another principal) re-stamps the old
    seat's empty panes to the newcomer, whose placard binds and mints on
    them.

## 5. What it touches (the audit-bearing surfaces)

`usr/tapestryd/src/pane.rs` (roots/active; recompute; the vanish rule),
`server.rs` (the switch as a structural pass; the backgrounding predicate;
the chords; the header line; the `workspace N` verb on the LAYOUT file under
`actor_may_switch`), `chords.rs` (the nine keys), `usr/halcyond/src/{session,status}.rs`
(the two numbers), `usr/halcyon` (the tool verb), `docs/HALCYON.md` 13 +
`HALCYON-VISUAL` 6 (the model, once ratified), AUDIT-TRIGGERS (a new row:
the dormancy predicate widened; I-32 on the count; the switch's fan).
Sub-chunks: W-1 the tree + the switch + the header (tapestryd, gated by a
battery leg: switch, dormant, return, vanish); W-2 the bar + the tool;
W-3 the gate leg in ls-gfx-session (Super+2 creates, the bar reads 2/2,
Super+1 returns, the bar reads 2/1). One Fable round over W-1..W-3.

## 6. Also owed a vote (the other two mockup-adjacent items; same doc so one round-trip settles all three)

- **The tag bar's pills** (HALCYON-VISUAL 4.1: `name │ active pill · muted
  pills … trail`; "the pill contents are commands, and clicking one runs
  it" -- acme's tag). Nothing produces pills today: the registry has no
  mark for them. Proposed: `mark k=pill;text=<command>` (BEACON 12.2
  amendment, the `cmd`/`prog` growth policy), emitted by a program that
  wants a command on its bar (nora: `:w`, `:q`; ut: none), rendered as the
  muted pills; the first one active; a click types it into the tile (the
  H-3c menu's "types the verb" path, no new authority). The welcome mockup
  shows no pills, so this is the editor's delta, not the composition's.
- **The condition count** (HALCYON-VISUAL 6's `⊢ 1 error`). Proposed:
  `mark k=diag;count=<n>` from a program with diagnostics (nora's LSP
  count), shown in the condition slot while that tile is focused, cleared
  by the next `prog` mark; absent, the slot shows the exit word as today.
  The welcome mockup shows `⊢ ok`, so this too is the editor's delta.

Both are registry amendments with a producer in nora and a consumer in
halcyond; neither changes authority. Neither is built.

## 7. For the operator -- ANSWERED 2026-09-15

1. **(A) live workspaces**, with layout names as the naming. (B) was
   declined on the doc's own argument: a switch that spawns the layout's
   tags and abandons the live tree is a layout menu, not a workspace.
2. **The section 4 package accepted AS PROPOSED**: the i3 vanish rule (an
   inactive workspace with no hosted leaf drops at the next reconcile, the
   active one never), `MAX_WORKSPACES` = 9 as the I-32 bound, Super+1..9 to
   switch and Super+Shift+1..9 to move the focused leaf, and the `layout`
   header line (`workspaces N active K`) as the channel -- NO `workspace/`
   subtree.
3. **Both marks ratified as BEACON 12.2 amendments, build sequenced AFTER
   I-8/I-9** -- neither is needed to close the composition mockup (the
   welcome shows no pills and a plain ok condition), so they are the
   editor's delta and land with nora's chrome work, not inside this arc.

The questions as they were put:

1. (A) live workspaces with layout names, or (B) layouts as the list, or
   keep the deferral.
2. If (A): the vanish rule (i3) and the bound of 9; Super+1..9 /
   Super+Shift+1..9 as the defaults; the `layout` header line as the
   channel (no `workspace/` subtree).
3. The two marks (`pill`, `diag`) as 12.2 amendments -- or a different
   channel for the editor's chrome.
